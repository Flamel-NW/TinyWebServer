#include "server.h"
#include "config.h"
#include "log.h"
#include "utils.h"

#include <algorithm>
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
constexpr auto queue_timeout = chrono::seconds(15);
constexpr auto execution_timeout = chrono::seconds(15);
constexpr auto linger_timeout = chrono::seconds(1);
constexpr auto drain_timeout = chrono::seconds(5);
}

Server::Server(const Config& config, const sigset_t& stop_signals, size_t queue_capacity)
    : port_(config.port), opt_linger_(config.opt_linger),
      listenfd_trig_mode_(config.trig_mode & 2), connfd_trig_mode_(config.trig_mode & 1),
      actor_pattern_(config.actor_pattern), root_(config.root_dir),
      db_pool_(config.conn_pool_size), users_(db_pool_) {
    signal_fd_ = signalfd(-1, &stop_signals, SFD_NONBLOCK | SFD_CLOEXEC);
    check_system(signal_fd_ >= 0, "signalfd");

    if (!Log::get_instance()->init("./ServerLog", config.close_log, 2000, 800000,
                                   config.write_log ? 800 : 0))
        throw runtime_error("Cannot initialize server log");

    if (!config.close_log)
        listener_log_.emplace();
    thread_pool_ = make_unique<ThreadPool>(config.thread_pool_size, queue_capacity);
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
    listener_log_.reset();
    // 所有日志生产者退出后再排空队列并回收写线程。
    Log::get_instance()->shutdown();
    while (!connections_.empty()) {
        auto it = connections_.begin();
        it->second.task.finish(); // 所有任务已结束，丢弃未消费的结果。
        close_conn(it->first);
    }

    if (completion_fd_ >= 0)
        close(completion_fd_);
    if (epollfd_ >= 0)
        close(epollfd_);
    close(signal_fd_);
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
    check_system(register_listener(), "epoll listener");
    check_system(Utils::add_fd(epollfd_, signal_fd_, STOP_SIGNAL, EPOLLIN), "epoll signalfd");
    check_system(Utils::add_fd(epollfd_, completion_fd_, COMPLETIONS, EPOLLIN), "epoll eventfd");
}

bool Server::register_listener() {
    uint32_t events = EPOLLIN;
    if (listenfd_trig_mode_)
        events |= EPOLLET;
    return Utils::add_fd(epollfd_, listenfd_, LISTENER, events);
}

void Server::schedule_accept_retry(int error) {
    // 监听套接字已移出 epoll，复用单调时钟定时器，等待期间仍处理其他连接。
    accept_backoff_ = clamp(accept_backoff_ * 2, chrono::milliseconds(10), chrono::milliseconds(250));
    accept_retry_.expire = TimerUtil::Clock::now() + accept_backoff_;
    timers_.add_timer(&accept_retry_);
    if (listener_log_)
        listener_log_->record(error, accept_backoff_);
}

void Server::event_loop() {
    for (;;) {
        auto now = TimerUtil::Clock::now();
        int timeout = timers_.wait_ms(now);
        if (drain_deadline_) {
            if (connections_.empty() || now >= *drain_deadline_)
                return;
            const int remaining = chrono::ceil<chrono::milliseconds>(*drain_deadline_ - now).count();
            if (timeout < 0 || timeout > remaining)
                timeout = remaining;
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

        now = TimerUtil::Clock::now();
        while (auto* timer = timers_.pop_expired(now)) {
            if (timer == &accept_retry_) {
                // ADD 会重新检查就绪状态，ET 队列中原有的连接无需等下一次接入。
                if (!register_listener()) {
                    const int error = errno;
                    if (error != ENOMEM && error != ENOSPC)
                        throw system_error(error, generic_category(), "resume epoll listener");
                    schedule_accept_retry(error);
                }
                continue;
            }
            auto& task = connections_.at(timer->id).task;
            if (task.pending()) {
                // 已领取的任务从实际开始时计时，排队时间不占用执行预算。
                auto started = task.cancel_or_get_start();
                if (started && *started + execution_timeout > now) {
                    timer->expire = *started + execution_timeout;
                    timers_.add_timer(timer);
                    continue;
                }
            }
            close_conn(timer->id);
        }
    }
}

void Server::begin_drain() {
    drain_deadline_ = TimerUtil::Clock::now() + drain_timeout;
    timers_.del_timer(&accept_retry_);
    close(listenfd_);
    listenfd_ = -1;
    // 已回到等读状态的长连接也可能还有数据在内核发送队列中。
    for (auto it = connections_.begin(); it != connections_.end();) {
        auto current = it++;
        Connection& conn = current->second;
        if (conn.lingering)
            continue;
        if (conn.task.pending() || conn.http.has_pending_write()) {
            // 响应共用排空期限。半关闭后再单独限制等待对端 EOF 的时间。
            timers_.del_timer(&conn.timer);
            conn.http.stop_keep_alive();
        } else if (conn.http.has_sent_response()) {
            begin_linger(current->first, conn);
        } else {
            close_conn(current->first);
        }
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
            const int error = errno;
            if (error == EINTR || error == ECONNABORTED)
                continue;
            if (error == EAGAIN || error == EWOULDBLOCK) {
                accept_backoff_ = {};
                return;
            }
            // EMFILE、ENFILE、ENOBUFS、ENOMEM 等错误未读尽队列。暂停监听也避免 LT 忙等。
            check_system(epoll_ctl(epollfd_, EPOLL_CTL_DEL, listenfd_, nullptr) == 0, "pause epoll listener");
            schedule_accept_retry(error);
            return;
        }
        accept_backoff_ = {};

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

void Server::delay_timer(TimerUtil& timer, TimerUtil::Clock::duration timeout) {
    timer.expire = TimerUtil::Clock::now() + timeout;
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
        if (conn.task.pending())
            shutdown(conn.fd, SHUT_RDWR);
    }

    // 在途任务仍可能读写 fd 和映射，收到完成结果后才能销毁连接。
    if (!conn.task.pending()) {
        close(conn.fd);
        connections_.erase(it);
    }
}

void Server::dispatch(uint64_t id, uint32_t events) {
    auto it = connections_.find(id);
    if (it == connections_.end() || it->second.closing || it->second.task.pending())
        return;
    Connection& conn = it->second;
    if (conn.lingering) {
        discard_input(id, conn);
        return;
    }
    if (events & (EPOLLERR | EPOLLHUP)) {
        close_conn(id);
        return;
    }

    const bool writing = events & EPOLLOUT;
    if (drain_deadline_ && !writing) {
        close_conn(id);
        return;
    }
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
    if (!drain_deadline_)
        delay_timer(conn.timer, queue_timeout);
    conn.task.enqueue(drain_deadline_.value_or(conn.timer.expire));
    bool accepted = thread_pool_->append([this, id, http, task = &conn.task, operation, half_closed] {
        HttpConn::Action action = HttpConn::Action::Close;
        if (!task->try_start(TimerUtil::Clock::now())) {
            post_completion({id, action});
            return;
        }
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
        conn.task.finish();
        if (operation == HttpConn::Action::Write) {
            // 已开始的响应不能改发 503。队满时由事件循环推进一次，短写后重挂 EPOLLOUT。
            apply_result(id, http->write(/*single_write=*/true));
            return;
        }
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
        if (it == connections_.end() || !it->second.task.pending())
            continue;
        auto& conn = it->second;
        conn.task.finish();
        auto action = result.action;
        // Proactor 的首次非阻塞写仍由事件循环执行。
        if (!actor_pattern_ && !conn.closing && action == HttpConn::Action::Write)
            action = conn.http.write();
        apply_result(result.id, action);
    }
}

void Server::apply_result(uint64_t id, HttpConn::Action action) {
    Connection& conn = connections_.at(id);
    if (conn.closing || action == HttpConn::Action::Close) {
        close_conn(id);
        return;
    }
    // 停机前已经生成的响应头可能仍允许复用。写完后即使返回 Read/Process 也不再派发。
    if (action == HttpConn::Action::Finish || (drain_deadline_ && action != HttpConn::Action::Write)) {
        if (!drain_deadline_ && !opt_linger_ && !conn.http.rejected_early())
            close_conn(id);
        else
            begin_linger(id, conn);
        return;
    }
    if (action == HttpConn::Action::Process) {
        submit(id, action);
        return;
    }
    if (!drain_deadline_)
        delay_timer(conn.timer, idle_timeout);
    uint32_t event = action == HttpConn::Action::Read ? EPOLLIN : EPOLLOUT;
    if (!Utils::modify_fd(epollfd_, conn.fd, id, client_events(event)))
        close_conn(id);
}

void Server::begin_linger(uint64_t id, Connection& conn) {
    if (shutdown(conn.fd, SHUT_WR) != 0) {
        close_conn(id);
        return;
    }
    conn.lingering = true;
    conn.timer.expire = TimerUtil::Clock::now() + linger_timeout;
    if (drain_deadline_)
        conn.timer.expire = min(conn.timer.expire, *drain_deadline_);
    // 已挂入的空闲定时器原地调整，排空过程中摘除的定时器重新挂入。
    timers_.add_timer(&conn.timer);
    discard_input(id, conn);
}

void Server::discard_input(uint64_t id, Connection& conn) {
    // 带未读输入直接 close 可能复位 TCP，丢掉已经交给内核的响应尾部。
    // 每轮最多读 64 KiB。重挂 ONESHOT 后即使在 ET 模式下也可继续处理剩余数据。
    char buffer[8192];
    for (int i = 0; i < 8; ++i) {
        const auto count = recv(conn.fd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (count > 0 || (count < 0 && errno == EINTR))
            continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        close_conn(id);
        return;
    }
    if (!Utils::modify_fd(epollfd_, conn.fd, id, client_events(EPOLLIN)))
        close_conn(id);
}
