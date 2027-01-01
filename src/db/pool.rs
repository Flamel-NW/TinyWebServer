use mysql::{Conn, OptsBuilder};
use std::env;
use std::fs::File;
use std::io::Read;
use std::sync::{Condvar, Mutex};
use std::time::{Duration, Instant};
use zeroize::Zeroizing;

fn password() -> Result<String, &'static str> {
    let secret = match (
        env::var_os("TWS_DB_PASSWORD_FILE"),
        env::var_os("TWS_DB_PASSWORD"),
    ) {
        (Some(_), Some(_)) => {
            return Err("Specify only one of TWS_DB_PASSWORD_FILE and TWS_DB_PASSWORD")
        }
        (Some(path), None) => {
            let mut text = Zeroizing::new(String::new());
            File::open(path)
                .and_then(|f| f.take(4096).read_to_string(&mut text))
                .map_err(|_| "Cannot read TWS_DB_PASSWORD_FILE")?;
            if text.len() == 4096 {
                return Err("TWS_DB_PASSWORD_FILE too large");
            }
            if text.ends_with('\n') {
                text.pop();
            }
            if text.ends_with('\r') {
                text.pop();
            }
            if text.contains(['\r', '\n', '\0']) {
                return Err("Expected a single line in TWS_DB_PASSWORD_FILE");
            }
            std::mem::take(&mut *text)
        }
        (None, Some(s)) => s.into_string().map_err(|_| "Invalid TWS_DB_PASSWORD")?,
        _ => String::new(),
    };
    if secret.is_empty() {
        return Err("Set TWS_DB_PASSWORD_FILE or TWS_DB_PASSWORD");
    }
    Ok(secret)
}

pub(super) fn connect() -> Result<Conn, &'static str> {
    let user = env::var("TWS_DB_USER")
        .ok()
        .filter(|s| !s.is_empty())
        .ok_or("Set TWS_DB_USER")?;
    let database = env::var("TWS_DB_NAME")
        .ok()
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| "tiny_web_server".into());
    let socket = env::var("MYSQL_UNIX_PORT").unwrap_or_else(|_| "/run/mysqld/mysqld.sock".into());
    let timeout = Some(Duration::from_secs(3));
    let opts = OptsBuilder::new()
        .user(Some(user))
        .pass(Some(password()?))
        .db_name(Some(database))
        .socket(Some(socket))
        .prefer_socket(false)
        .read_timeout(timeout)
        .write_timeout(timeout)
        .init(vec!["SET NAMES utf8mb4", "SET autocommit=1"]);
    Conn::new(opts).map_err(|_| "MySQL connection failed")
}

struct State {
    idle: Vec<Conn>,
    missing: usize,
    repairing: bool,
    retry_at: Instant,
    stopped: bool,
}

pub(super) struct Pool {
    capacity: usize,
    state: Mutex<State>,
    available: Condvar,
}

impl Pool {
    pub fn open(capacity: usize) -> Result<Self, &'static str> {
        if capacity == 0 {
            return Err("Invalid MySQL pool size");
        }
        let mut idle = Vec::with_capacity(capacity);
        for _ in 0..capacity {
            idle.push(connect()?);
        }
        super::validate(&mut idle[0])?;
        Ok(Self {
            capacity,
            state: Mutex::new(State {
                idle,
                missing: 0,
                repairing: false,
                retry_at: Instant::now(),
                stopped: false,
            }),
            available: Condvar::new(),
        })
    }

    pub fn stop(&self) {
        self.state.lock().unwrap().stopped = true;
        self.available.notify_all();
    }

    /// 探测和重连均在锁外执行。每次借用最多重连一次，其他线程可同时归还健康连接。
    fn acquire(&self) -> Option<Conn> {
        let deadline = Instant::now() + Duration::from_secs(1);
        let mut state = self.state.lock().unwrap();
        let mut attempted = false;
        let mut probes = self.capacity;
        while !state.stopped && Instant::now() < deadline {
            if !state.idle.is_empty() {
                probes = probes.checked_sub(1)?;
                let mut db = state.idle.pop()?;
                drop(state);
                if db.ping().is_ok() {
                    return Some(db);
                }
                drop(db);
                state = self.state.lock().unwrap();
                state.missing += 1;
                self.available.notify_one();
                continue;
            }
            if attempted {
                return None;
            }
            let repair = state.missing > 0 && !state.repairing;
            if repair && Instant::now() >= state.retry_at {
                attempted = true;
                state.repairing = true;
                drop(state);
                let result = connect();
                state = self.state.lock().unwrap();
                state.repairing = false;
                self.available.notify_all();
                if let Ok(db) = result {
                    state.missing -= 1;
                    return Some(db);
                }
                state.retry_at = Instant::now() + Duration::from_millis(100);
            } else {
                let wake = if repair {
                    deadline.min(state.retry_at)
                } else {
                    deadline
                };
                state = self
                    .available
                    .wait_timeout(state, wake.saturating_duration_since(Instant::now()))
                    .unwrap()
                    .0;
            }
        }
        None
    }

    pub fn run<T>(&self, f: impl FnOnce(&mut Conn) -> T) -> Option<T> {
        let mut db = self.acquire()?;
        if self.state.lock().unwrap().stopped {
            return None;
        }
        let result = f(&mut db);
        self.state.lock().unwrap().idle.push(db);
        self.available.notify_one();
        Some(result)
    }
}
