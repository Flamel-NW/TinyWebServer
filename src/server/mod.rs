mod http;
mod task;

use self::http::{Action, Http};
use self::task::{Completion, Phase, Task};
use crate::config::Config;
use crate::db::Users;
use crate::log::{ListenerLog, Logger};
use crate::response::{Response, Site};
use crate::ThreadPool;
use nix::errno::Errno;
use nix::sys::epoll::{Epoll, EpollCreateFlags, EpollEvent, EpollFlags as Flags, EpollTimeout};
use nix::sys::eventfd::{EfdFlags, EventFd};
use nix::sys::signal::{SigSet, Signal};
use nix::sys::signalfd::{SfdFlags, SignalFd};
use socket2::{Domain, Socket, Type};
use std::collections::{BTreeSet, HashMap};
use std::io::{self, Read};
use std::net::{Ipv4Addr, Shutdown, SocketAddrV4, TcpListener, TcpStream};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, Instant};

const LISTENER: u64 = 0;
const STOP: u64 = 1;
const COMPLETIONS: u64 = 2;
const TIMEOUT: Duration = Duration::from_secs(15);
const DRAIN: Duration = Duration::from_secs(5);
const LINGER: Duration = Duration::from_secs(1);

struct App {
    site: Site,
    users: Users,
    log: Arc<Logger>,
    deadline: OnceLock<Instant>,
}

struct Connection {
    id: u64,
    socket: Arc<TcpStream>,
}

// Http 只由事件循环或一个工作线程独占。任务在途时仍可通过 socket 停止网络 I/O。
enum State {
    Ready(Box<Http>),
    Pending(Arc<Mutex<Phase>>),
    Lingering,
}

struct Slot {
    conn: Connection,
    state: State,
    end: Instant,
}

#[derive(Default)]
struct Clients {
    slots: HashMap<u64, Slot>,
    timers: BTreeSet<(Instant, u64)>,
}

impl Clients {
    fn insert(&mut self, conn: Connection, state: State, end: Instant) {
        debug_assert!(!self.slots.contains_key(&conn.id));
        self.timers.insert((end, conn.id));
        self.slots.insert(conn.id, Slot { conn, state, end });
    }

    fn take(&mut self, id: u64) -> Option<Slot> {
        let slot = self.slots.remove(&id)?;
        self.timers.remove(&(slot.end, id));
        Some(slot)
    }

    fn expire(&mut self, now: Instant) {
        while let Some(&(end, id)) = self.timers.first() {
            if end > now {
                break;
            }
            let Slot { conn, state, .. } = self.take(id).unwrap();
            if let State::Pending(phase) = state {
                let running = phase.lock().unwrap().expire(now);
                if let Some(deadline) = running {
                    self.insert(conn, State::Pending(phase), deadline);
                } else {
                    let _ = conn.socket.shutdown(Shutdown::Both);
                }
            }
        }
    }
}

struct Server {
    config: Config,
    app: Arc<App>,
    workers: ThreadPool<Task>,
    listener_log: Option<ListenerLog>,
    epoll: Epoll,
    signals: SignalFd,
    wake: Arc<EventFd>,
    completed: Arc<Mutex<Vec<Completion>>>,
    listener: Option<TcpListener>,
    retry_at: Option<Instant>,
    backoff: Duration,
    clients: Clients,
    next_id: u64,
}

fn setup_signals() -> nix::Result<SignalFd> {
    // 在创建线程前屏蔽停止信号，线程回收及日志排空期间也保留屏蔽字。
    let mut mask = SigSet::empty();
    mask.add(Signal::SIGTERM);
    mask.add(Signal::SIGINT);
    mask.thread_block()?;
    let mut ignored = SigSet::empty();
    ignored.add(Signal::SIGPIPE);
    ignored.add(Signal::SIGXFSZ);
    ignored.thread_block()?;
    SignalFd::with_flags(&mask, SfdFlags::SFD_CLOEXEC | SfdFlags::SFD_NONBLOCK)
}

pub fn run(config: Config, queue_capacity: usize) -> Result<(), Box<dyn std::error::Error>> {
    let signals = setup_signals()?;
    let site = Site::open(&config.root)
        .map_err(|e| format!("无法打开静态资源目录 {} ({e})", config.root.display()))?;
    let users = Users::open(config.connections)?;
    let log = Arc::new(Logger::new(config.no_log, config.async_log)?);
    let listener_log = if config.no_log {
        None
    } else {
        Some(ListenerLog::new(log.clone())?)
    };
    let app = Arc::new(App {
        site,
        users,
        log,
        deadline: OnceLock::new(),
    });
    let listener = Socket::new(Domain::IPV4, Type::STREAM, None)?;
    listener.set_reuse_address(true)?;
    listener.set_nonblocking(true)?;
    listener.bind(&SocketAddrV4::new(Ipv4Addr::UNSPECIFIED, config.port).into())?;
    listener.listen(nix::libc::SOMAXCONN)?;
    let epoll = Epoll::new(EpollCreateFlags::EPOLL_CLOEXEC)?;
    let wake = Arc::new(EventFd::from_flags(
        EfdFlags::EFD_CLOEXEC | EfdFlags::EFD_NONBLOCK,
    )?);
    epoll.add(&signals, EpollEvent::new(Flags::EPOLLIN, STOP))?;
    epoll.add(&*wake, EpollEvent::new(Flags::EPOLLIN, COMPLETIONS))?;
    let completed = Arc::new(Mutex::new(Vec::new()));
    let workers = {
        let app = app.clone();
        let wake = wake.clone();
        let completed = completed.clone();
        let reactor = config.reactor;
        ThreadPool::build(
            config.threads,
            queue_capacity,
            reactor,
            move |task: Task| {
                let result = task.run(&app, reactor);
                let first = {
                    let mut ready = completed.lock().unwrap();
                    ready.push(result);
                    ready.len() == 1
                };
                // 同一批完成结果只唤醒一次。系统调用期间不持有队列锁。
                if first {
                    while wake.write(1) == Err(Errno::EINTR) {}
                }
            },
        )?
    };
    let mut server = Server {
        config,
        app,
        workers,
        listener_log,
        epoll,
        signals,
        wake,
        completed,
        listener: Some(listener.into()),
        retry_at: None,
        backoff: Duration::ZERO,
        clients: Clients::default(),
        next_id: COMPLETIONS + 1,
    };
    server.register_listener()?;
    server.event_loop()?;
    Ok(())
}

impl Drop for Server {
    fn drop(&mut self) {
        self.listener.take();
        self.workers.cancel_pending();
        for slot in self.clients.slots.values() {
            if let State::Pending(phase) = &slot.state {
                *phase.lock().unwrap() = Phase::Cancelled;
            }
            let _ = slot.conn.socket.shutdown(Shutdown::Both);
        }
        self.app.users.stop();
        // 字段按声明顺序析构，工作线程和监听上报线程各自持有日志引用。
    }
}

impl Server {
    fn register_listener(&self) -> nix::Result<()> {
        let mut flags = Flags::EPOLLIN;
        if self.config.listener_et {
            flags |= Flags::EPOLLET;
        }
        self.epoll.add(
            self.listener.as_ref().unwrap(),
            EpollEvent::new(flags, LISTENER),
        )
    }

    fn retry(&mut self, error: i32) {
        self.backoff =
            (self.backoff * 2).clamp(Duration::from_millis(10), Duration::from_millis(250));
        self.retry_at = Some(Instant::now() + self.backoff);
        if let Some(log) = &self.listener_log {
            log.record(error, self.backoff);
        }
    }

    fn accept(&mut self) -> nix::Result<()> {
        let Some(listener) = &self.listener else {
            return Ok(());
        };
        loop {
            match listener.accept() {
                Ok((socket, _)) => {
                    self.backoff = Duration::ZERO;
                    if socket.set_nonblocking(true).is_err() {
                        continue;
                    }
                    if self.clients.slots.len() >= 65_536 {
                        let _ = Response::busy().write(&socket, true);
                    } else {
                        let id = self.next_id;
                        self.next_id += 1;
                        if self.epoll.add(&socket, self.interest(id, false)).is_ok() {
                            let conn = Connection {
                                id,
                                socket: Arc::new(socket),
                            };
                            self.clients.insert(
                                conn,
                                State::Ready(Box::default()),
                                Instant::now() + TIMEOUT,
                            );
                        }
                    }
                    if !self.config.listener_et {
                        break;
                    }
                }
                Err(e)
                    if matches!(
                        e.kind(),
                        io::ErrorKind::Interrupted | io::ErrorKind::ConnectionAborted
                    ) =>
                {
                    continue
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                    self.backoff = Duration::ZERO;
                    break;
                }
                Err(e) => {
                    self.epoll.delete(listener)?;
                    self.retry(e.raw_os_error().unwrap_or_default());
                    break;
                }
            }
        }
        Ok(())
    }

    fn interest(&self, id: u64, writing: bool) -> EpollEvent {
        let mut flags = if writing {
            Flags::EPOLLOUT
        } else {
            Flags::EPOLLIN | Flags::EPOLLRDHUP
        };
        if self.config.client_et {
            flags |= Flags::EPOLLET;
        }
        EpollEvent::new(flags | Flags::EPOLLONESHOT, id)
    }

    fn rearm(&mut self, conn: Connection, state: State, writing: bool, end: Instant) {
        let mut event = self.interest(conn.id, writing);
        if self.epoll.modify(&*conn.socket, &mut event).is_ok() {
            self.clients.insert(conn, state, end);
        }
    }

    fn event_loop(&mut self) -> nix::Result<()> {
        let mut events = vec![EpollEvent::empty(); 4096];
        let mut batch = Vec::new();
        loop {
            let now = Instant::now();
            let deadline = self.app.deadline.get().copied();
            if deadline.is_some_and(|end| now >= end) {
                return Ok(());
            }
            self.clients.expire(now);
            if self.retry_at.is_some_and(|end| now >= end) {
                self.retry_at = None;
                match self.register_listener() {
                    Ok(()) => (),
                    Err(e @ (Errno::ENOMEM | Errno::ENOSPC)) => self.retry(e as i32),
                    Err(e) => return Err(e),
                }
            }
            if deadline.is_some() && self.clients.slots.is_empty() {
                return Ok(());
            }
            let next = self.clients.timers.first().map(|entry| entry.0);
            let timeout = [next, deadline, self.retry_at]
                .into_iter()
                .flatten()
                .min()
                .map(|end| {
                    end.saturating_duration_since(Instant::now())
                        .as_nanos()
                        .div_ceil(1_000_000)
                })
                .map_or(EpollTimeout::NONE, |ms| {
                    EpollTimeout::try_from(ms).unwrap_or(EpollTimeout::MAX)
                });
            let count = match self.epoll.wait(&mut events, timeout) {
                Err(Errno::EINTR) => continue,
                result => result?,
            };
            for event in &events[..count] {
                if self
                    .app
                    .deadline
                    .get()
                    .is_some_and(|end| Instant::now() >= *end)
                {
                    return Ok(());
                }
                match event.data() {
                    STOP => {
                        while self.signals.read_signal()?.is_some() {}
                        self.begin_drain();
                    }
                    LISTENER => self.accept()?,
                    COMPLETIONS => self.completions(&mut batch),
                    id => self.dispatch(id, event.events()),
                }
            }
        }
    }

    fn begin_drain(&mut self) {
        if self.listener.take().is_none() {
            return;
        }
        let deadline = Instant::now() + DRAIN;
        let _ = self.app.deadline.set(deadline);
        self.retry_at = None;
        let ids: Vec<_> = self.clients.slots.keys().copied().collect();
        for id in ids {
            let Slot { conn, state, end } = self.clients.take(id).unwrap();
            match state {
                State::Lingering => self.clients.insert(conn, state, end),
                State::Ready(http) if !http.writing() => {
                    if http.sent_response {
                        self.linger(conn);
                    }
                }
                // 已派发任务仍在领取时检查原排队期限。当前响应共享完整排空期限。
                _ => self.clients.insert(conn, state, deadline),
            }
        }
    }

    fn linger(&mut self, conn: Connection) {
        if conn.socket.shutdown(Shutdown::Write).is_ok() {
            self.discard(conn, Instant::now() + LINGER);
        }
    }

    fn discard(&mut self, conn: Connection, end: Instant) {
        let mut buffer = [0; 8192];
        for _ in 0..8 {
            match (&*conn.socket).read(&mut buffer) {
                Ok(0) => return,
                Ok(_) => (),
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                Err(_) => return,
            }
        }
        self.rearm(conn, State::Lingering, false, end);
    }

    fn dispatch(&mut self, id: u64, flags: Flags) {
        let Some(Slot { conn, state, end }) = self.clients.take(id) else {
            return;
        };
        let mut http = match state {
            State::Ready(http) => http,
            State::Lingering => return self.discard(conn, end),
            State::Pending(_) => return self.clients.insert(conn, state, end),
        };
        if flags.intersects(Flags::EPOLLERR | Flags::EPOLLHUP) {
            return;
        }
        let writing = flags.contains(Flags::EPOLLOUT);
        if !writing && self.app.deadline.get().is_some() {
            return;
        }
        let drain_read = self.config.client_et || flags.contains(Flags::EPOLLRDHUP);
        if self.config.reactor {
            let op = if writing { Action::Write } else { Action::Read };
            self.submit(conn, http, op, drain_read);
        } else {
            let action = if writing {
                http.write(&conn.socket, false)
            } else {
                http.read(&conn.socket, drain_read)
            };
            self.apply(conn, http, action);
        }
    }

    fn submit(&mut self, conn: Connection, http: Box<Http>, action: Action, drain_read: bool) {
        let end = self
            .app
            .deadline
            .get()
            .copied()
            .unwrap_or_else(|| Instant::now() + TIMEOUT);
        let phase = Arc::new(Mutex::new(Phase::Queued(end)));
        let task = Task {
            id: conn.id,
            socket: conn.socket.clone(),
            http,
            phase: phase.clone(),
            action,
            drain_read,
        };
        match self.workers.try_submit(task) {
            Ok(()) => self.clients.insert(conn, State::Pending(phase), end),
            Err(task) => {
                let mut http = task.http;
                // 已有响应必须续写原内容。只允许对新请求返回 503。
                if action != Action::Write {
                    http.busy();
                }
                let next = http.write(&conn.socket, true);
                self.apply(conn, http, next);
            }
        }
    }

    fn completions(&mut self, batch: &mut Vec<Completion>) {
        while self.wake.read() == Err(Errno::EINTR) {}
        // 新结果留给下一轮 epoll，避免连续流水线任务占住事件循环。
        std::mem::swap(batch, &mut *self.completed.lock().unwrap());
        for Completion {
            id,
            mut http,
            mut action,
        } in batch.drain(..)
        {
            let Some(slot) = self.clients.take(id) else {
                continue;
            };
            if !self.config.reactor && action == Action::Write {
                action = http.write(&slot.conn.socket, false);
            }
            self.apply(slot.conn, http, action);
        }
    }

    fn apply(&mut self, conn: Connection, http: Box<Http>, action: Action) {
        let draining = self.app.deadline.get().is_some();
        if action == Action::Close {
            return;
        }
        if action == Action::Finish || (draining && action != Action::Write) {
            if draining || self.config.linger || http.rejected_early {
                self.linger(conn);
            }
        } else if action == Action::Process {
            self.submit(conn, http, action, false);
        } else {
            self.rearm(
                conn,
                State::Ready(http),
                action == Action::Write,
                Instant::now() + TIMEOUT,
            );
        }
    }
}
