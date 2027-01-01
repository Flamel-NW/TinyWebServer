use super::http::{Action, Http};
use super::{App, TIMEOUT};
use std::net::TcpStream;
use std::sync::{Arc, Mutex};
use std::time::Instant;

/// 领取与取消共享同一短临界区，执行预算从实际领取时间开始。
pub(super) enum Phase {
    Queued(Instant),
    Running(Instant),
    Cancelled,
}

impl Phase {
    fn start(&mut self, now: Instant) -> bool {
        if matches!(*self, Self::Queued(end) if now < end) {
            *self = Self::Running(now + TIMEOUT);
            true
        } else {
            false
        }
    }

    pub fn expire(&mut self, now: Instant) -> Option<Instant> {
        if let Self::Running(end) = *self {
            if end > now {
                return Some(end);
            }
        }
        *self = Self::Cancelled;
        None
    }
}

pub(super) struct Task {
    pub id: u64,
    pub socket: Arc<TcpStream>,
    pub http: Box<Http>,
    pub phase: Arc<Mutex<Phase>>,
    pub action: Action,
    pub drain_read: bool,
}

pub(super) struct Completion {
    pub id: u64,
    pub http: Box<Http>,
    pub action: Action,
}

impl Task {
    pub fn run(mut self, app: &App, reactor: bool) -> Completion {
        let now = Instant::now();
        let mut action = self.action;
        if app.deadline.get().is_some_and(|end| now >= *end)
            || !self.phase.lock().unwrap().start(now)
        {
            action = Action::Close;
        }
        if action == Action::Read {
            action = self.http.read(&self.socket, self.drain_read);
        }
        if action == Action::Process {
            action = self.http.process(app);
        }
        if reactor && action == Action::Write {
            action = self.http.write(&self.socket, false);
        }
        Completion {
            id: self.id,
            http: self.http,
            action,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn queue_and_execution_deadlines() {
        let now = Instant::now();
        let mut late = Phase::Queued(now);
        assert!(!late.start(now));
        assert_eq!(late.expire(now), None);
        assert!(!late.start(now - TIMEOUT));

        let mut running = Phase::Queued(now + TIMEOUT);
        let start = now + TIMEOUT / 2;
        assert!(running.start(start));
        assert_eq!(running.expire(now + TIMEOUT), Some(start + TIMEOUT));
        assert_eq!(running.expire(start + TIMEOUT), None);
    }
}
