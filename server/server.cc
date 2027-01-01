#include "server.h"
#include "config.h"
#include "log.h"
#include "utils.h"

#include <cerrno>
#include <netinet/in.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <system_error>
#include <unistd.h>

using namespace std;

namespace {
void check_system(bool ok, const char* operation) {
    if (!ok)
        throw system_error(errno, generic_category(), operation);
}

constexpr auto idle_timeout = chrono::seconds(3 * Server::TIMESLOT);
constexpr auto linger_timeout = chrono::seconds(1);
constexpr auto drain_timeout = chrono::seconds(5);
}

Server::Server(const Config& config)
    : port_(config.port), opt_linger_(config.opt_linger),
      listenfd_trig_mode_(config.trig_mode & 2), connfd_trig_mode_(config.trig_mode & 1),
      actor_pattern_(config.actor_pattern), root_(config.root_dir),
      db_pool_(config.conn_pool_size), users_(db_pool_) {
    // 在创建任何线程之前屏蔽停机信号，统一交给 epoll 处理。
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    int err = pthread_sigmask(SIG_BLOCK, &mask, &old_mask_);
    if (err)
        throw system_error(err, generic_category(), "pthread_sigmask");
    signal(SIGPIPE, SIG_IGN);
    signal_fd_ = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    check_system(signal_fd_ >= 0, "signalfd");

    if (!Log::get_instance()->init("./ServerLog", config.close_log, 2000, 800000,
                                   config.write_log ? 800 : 0))
        throw runtime_error("Cannot initialize server log");

    thread_pool_ = make_unique<ThreadPool>(config.thread_pool_size);
}

Server::~Server() {
    if (listenfd_ >= 0)
        close(listenfd_);
    // 正常排空后连接表为空。到期或异常退出时停止尚未开始的任务和在途 I/O。
    if (!connections_.empty()) {
        thread_pool_->cancel_pending();
        for (auto& entry : connections_)
            shutdown(entry.second.fd, SHUT_RDWR);
    }
    // 工作线程最后一次投递完成结果前，连接、完成队列和 eventfd 均须有效。
    db_pool_.shutdown();
    thread_pool_->shutdown();
    // 所有日志生产者退出后再排空队列，恢复信号掩码前回收写线程。
    Log::get_instance()->shutdown();
    while (!connections_.empty()) {
        auto it = connections_.begin();
        it->second.pending = false; // 所有任务已结束，丢弃未消费的结果。
        close_conn(it->first);
    }

    if (completion_fd_ >= 0)
        close(completion_fd_);
    if (epollfd_ >= 0)
        close(epollfd_);
    close(signal_fd_);
    pthread_sigmask(SIG_SETMASK, &old_mask_, nullptr);
}

void Server::event_listen() {
    listenfd_ = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    check_system(listenfd_ >= 0, "socket");
    // 保持内核默认的非阻塞关闭。-o 1 的等待由 epoll 和定时器管理。
    int reuse = 1;
    check_system(setsockopt(listenfd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0,
                 "setsockopt SO_REUSEADDR");

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port_);
    check_system(bind(listenfd_, (sockaddr*)&address, sizeof(address)) == 0, "bind");
    check_system(listen(listenfd_, SOMAXCONN) == 0, "listen");

    epollfd_ = epoll_create1(EPOLL_CLOEXEC);
    check_system(epollfd_ >= 0, "epoll_create1");
    completion_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    check_system(completion_fd_ >= 0, "eventfd");
    uint32_t events = EPOLLIN;
    if (listenfd_trig_mode_)
        events |= EPOLLET;
    check_system(Utils::add_fd(epollfd_, listenfd_, LISTENER, events), "epoll listener");
    check_system(Utils::add_fd(epollfd_, signal_fd_, STOP_SIGNAL, EPOLLIN), "epoll signalfd");
    check_system(Utils::add_fd(epollfd_, completion_fd_, COMPLETIONS, EPOLLIN), "epoll eventfd");
}

void Server::event_loop() {
    for (;;) {
        auto now = TimerUtil::Clock::now();
        int timeout;
        if (drain_deadline_) {
            if (connections_.empty() || now >= *drain_deadline_)
                return;
            timeout = chrono::ceil<chrono::milliseconds>(*drain_deadline_ - now).count();
        } else {
            timeout = timers_.wait_ms(now);
        }
        int number = epoll_wait(epollfd_, events_, MAX_EVENT_NUMBER, timeout);
        if (number < 0 && errno == EINTR)
            continue;
        check_system(number >= 0, "epoll_wait");

        for (int i = 0; i < number; ++i) {
            if (drain_deadline_ && TimerUtil::Clock::now() >= *drain_deadline_)
                return;
            uint64_t id = events_[i].data.u64;
            if (id == STOP_SIGNAL) {
                signalfd_siginfo info;
                while (read(signal_fd_, &info, sizeof(info)) > 0) {}
                if (!drain_deadline_)
                    begin_drain();
            } else if (id == LISTENER) {
                if (!drain_deadline_)
                    accept_client_data();
            } else if (id == COMPLETIONS) {
                handle_completions();
            } else {
                dispatch(id, events_[i].events);
            }
        }

        if (drain_deadline_)
            continue;
        now = TimerUtil::Clock::now();
        while (auto* timer = timers_.pop_expired(now))
            close_conn(timer->id);
    }
}

void Server::begin_drain() {
    drain_deadline_ = TimerUtil::Clock::now() + drain_timeout;
    close(listenfd_);
    listenfd_ = -1;
    // 只排空已经派发的请求和等可写的响应。空闲或仍在等待读取的连接直接关闭。
    for (auto it = connections_.begin(); it != connections_.end();) {
        auto current = it++;
        Connection& conn = current->second;
        if (!conn.pending && !conn.http.has_pending_write())
            close_conn(current->first);
        else
            conn.http.stop_keep_alive();
    }
}

uint32_t Server::client_events(uint32_t events) const {
    if (connfd_trig_mode_)
        events |= EPOLLET;
    // 对端关闭发送方向后仍可接收响应。写阶段只等待可写，避免反复收到 RDHUP。
    if (events & EPOLLIN)
        events |= EPOLLRDHUP;
    return events | EPOLLONESHOT;
}

void Server::accept_client_data() {
    for (;;) {
        int fd = accept4(listenfd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                LOG_ERROR("Accept error: errno is %d", errno);
            return;
        }

        // 每次接入分配新编号，避免旧的 epoll 事件或任务命中复用的 fd。
        if (connections_.size() >= MAX_FD) {
            Utils::send_busy(fd);
            close(fd);
        } else {
            uint64_t id = next_id_++;
            Connection& conn = connections_[id];
            conn.fd = fd;
            conn.http.init(fd, root_, connfd_trig_mode_, &users_);
            conn.timer.id = id;
            conn.timer.expire = TimerUtil::Clock::now() + idle_timeout;
            timers_.add_timer(&conn.timer);
            if (!Utils::add_fd(epollfd_, fd, id, client_events(EPOLLIN)))
                close_conn(id);
        }
        if (!listenfd_trig_mode_)
            return;
    }
}

void Server::delay_timer(TimerUtil& timer) {
    timer.expire = TimerUtil::Clock::now() + idle_timeout;
    timers_.modify_timer(&timer);
}

void Server::close_conn(uint64_t id) {
    auto it = connections_.find(id);
    if (it == connections_.end())
        return;
    Connection& conn = it->second;
    if (!conn.closing) {
        conn.closing = true;
        epoll_ctl(epollfd_, EPOLL_CTL_DEL, conn.fd, nullptr);
        timers_.del_timer(&conn.timer);
        if (conn.pending)
            shutdown(conn.fd, SHUT_RDWR);
    }

    // 在途任务仍可能读写 fd 和映射，收到完成结果后才能销毁连接。
    if (!conn.pending) {
        close(conn.fd);
        connections_.erase(it);
    }
}

void Server::dispatch(uint64_t id, uint32_t events) {
    auto it = connections_.find(id);
    if (it == connections_.end() || it->second.closing || it->second.pending)
        return;
    Connection& conn = it->second;
    if (conn.lingering || (events & (EPOLLERR | EPOLLHUP))) {
        close_conn(id);
        return;
    }

    const bool writing = events & EPOLLOUT;
    if (drain_deadline_ && !writing) {
        close_conn(id);
        return;
    }
    if (!drain_deadline_)
        delay_timer(conn.timer);
    const bool half_closed = events & EPOLLRDHUP;
    // Proactor 在事件循环读写，Reactor 将非阻塞 I/O 一并交给工作线程。
    if (actor_pattern_) {
        submit(id, writing ? HttpConn::Action::Write : HttpConn::Action::Read, half_closed);
    } else if (writing) {
        apply_result(id, conn.http.write());
    } else if (conn.http.read_once(half_closed)) {
        submit(id, HttpConn::Action::Process);
    } else {
        close_conn(id);
    }
}

void Server::submit(uint64_t id, HttpConn::Action operation, bool half_closed) {
    Connection& conn = connections_.at(id);
    HttpConn* http = &conn.http;
    conn.pending = true;
    bool accepted = thread_pool_->append([this, id, http, operation, half_closed] {
        HttpConn::Action action = HttpConn::Action::Close;
        try {
            if (operation == HttpConn::Action::Write)
                action = http->write();
            else if (operation == HttpConn::Action::Process || http->read_once(half_closed)) {
                action = http->process();
                // Reactor 在本次任务内尝试写出，只有暂不可写时才等待 EPOLLOUT。
                if (actor_pattern_ && action == HttpConn::Action::Write)
                    action = http->write();
            }
        } catch (const exception& error) {
            LOG_ERROR("Request failed: %s", error.what());
        }
        post_completion({id, action});
    });
    if (!accepted) {
        conn.pending = false;
        if (operation != HttpConn::Action::Write)
            Utils::send_busy(conn.fd);
        close_conn(id);
    }
}

void Server::post_completion(Completion result) {
    {
        lock_guard<mutex> lock(completion_mutex_);
        completions_.push_back(result);
        if (completions_.size() > 1)
            return; // 同一批结果只需唤醒一次
    }
    // eventfd 只负责唤醒；结果及连接状态的可见性由互斥锁保证。
    while (eventfd_write(completion_fd_, 1) < 0 && errno == EINTR) {}
}

void Server::handle_completions() {
    eventfd_t count;
    while (eventfd_read(completion_fd_, &count) < 0 && errno == EINTR) {}
    deque<Completion> ready;
    {
        lock_guard<mutex> lock(completion_mutex_);
        ready.swap(completions_);
    }
    for (const auto& result : ready) {
        auto it = connections_.find(result.id);
        if (it == connections_.end() || !it->second.pending)
            continue;
        auto& conn = it->second;
        conn.pending = false;
        auto action = result.action;
        // Proactor 的首次非阻塞写仍由事件循环执行。
        if (!actor_pattern_ && !conn.closing && action == HttpConn::Action::Write)
            action = conn.http.write();
        apply_result(result.id, action);
    }
}

void Server::apply_result(uint64_t id, HttpConn::Action action) {
    Connection& conn = connections_.at(id);
    // 停机时不再读取新请求，也不派发同一批数据中的下一条流水线请求。
    if (conn.closing || action == HttpConn::Action::Close ||
        (drain_deadline_ && action != HttpConn::Action::Write)) {
        close_conn(id);
        return;
    }
    if (action == HttpConn::Action::Finish) {
        // 最后一次 writev 已完成。关闭写方向，让对端读到 EOF，等待期间不再派发请求。
        if (!opt_linger_ || shutdown(conn.fd, SHUT_WR) != 0 ||
            !Utils::modify_fd(epollfd_, conn.fd, id, client_events(EPOLLRDHUP))) {
            close_conn(id);
            return;
        }
        conn.lingering = true;
        conn.timer.expire = TimerUtil::Clock::now() + linger_timeout;
        timers_.modify_timer(&conn.timer);
        return;
    }
    if (action == HttpConn::Action::Process) {
        submit(id, action);
        return;
    }
    uint32_t event = action == HttpConn::Action::Read ? EPOLLIN : EPOLLOUT;
    if (!Utils::modify_fd(epollfd_, conn.fd, id, client_events(event)))
        close_conn(id);
}
