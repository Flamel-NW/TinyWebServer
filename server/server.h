#ifndef SERVER_H
#define SERVER_H

#include "http_conn.h"
#include "thread_pool.h"
#include "timer.h"
#include "user_store.h"

#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <signal.h>
#include <sys/epoll.h>
#include <unordered_map>

struct Config;

class Server {
public:
    enum {
        MAX_FD = 65536,
        MAX_EVENT_NUMBER = 10000,
        TIMESLOT = 5
    };

    explicit Server(const Config& config);
    ~Server();

    void event_listen();
    void event_loop();

private:
    enum : uint64_t { LISTENER, STOP_SIGNAL, COMPLETIONS, FIRST_CLIENT };

    // 事件循环独占连接表。任务在途时主线程只可设置 http 的原子关闭标志。
    struct Connection {
        int fd;
        HttpConn http;
        TimerUtil timer;
        bool pending = false;
        bool lingering = false;
        bool closing = false;
    };

    struct Completion {
        uint64_t id;
        HttpConn::Action action;
    };

    void accept_client_data();
    void begin_drain();
    void dispatch(uint64_t id, uint32_t events);
    void submit(uint64_t id, HttpConn::Action operation, bool half_closed = false);
    void post_completion(Completion result);
    void handle_completions();
    void apply_result(uint64_t id, HttpConn::Action action);
    void close_conn(uint64_t id);
    void delay_timer(TimerUtil& timer);
    uint32_t client_events(uint32_t events) const;

    const int port_;
    const bool opt_linger_;
    const bool listenfd_trig_mode_;
    const bool connfd_trig_mode_;
    const bool actor_pattern_;
    DocumentRoot root_;

    int listenfd_ = -1;
    int epollfd_ = -1;
    int signal_fd_ = -1;
    int completion_fd_ = -1;
    sigset_t old_mask_;
    epoll_event events_[MAX_EVENT_NUMBER];

    uint64_t next_id_ = FIRST_CLIENT;
    std::unordered_map<uint64_t, Connection> connections_;
    TimerList timers_;
    std::optional<TimerUtil::Clock::time_point> drain_deadline_;
    std::mutex completion_mutex_;
    std::deque<Completion> completions_;
    ConnPool db_pool_;
    UserStore users_;
    std::unique_ptr<ThreadPool> thread_pool_;
};

#endif
