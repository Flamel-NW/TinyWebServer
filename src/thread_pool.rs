use std::io;
use std::sync::{mpsc, Arc, Mutex};
use std::thread::{self, JoinHandle};

type Job = Box<dyn FnOnce() + Send>;

pub struct ThreadPool<T = Job> {
    workers: Vec<JoinHandle<()>>,
    sender: Option<mpsc::SyncSender<T>>,
}

impl ThreadPool {
    pub fn new(size: usize) -> Self {
        Self::with_handler(size, 10_000, |job: Job| job()).expect("无法创建工作线程")
    }

    pub fn execute(&self, f: impl FnOnce() + Send + 'static) {
        self.sender
            .as_ref()
            .unwrap()
            .send(Box::new(f))
            .expect("线程池已关闭");
    }
}

impl<T: Send + 'static> ThreadPool<T> {
    pub fn with_handler(
        size: usize,
        capacity: usize,
        handle: impl Fn(T) + Send + Sync + 'static,
    ) -> io::Result<Self> {
        if size == 0 || capacity == 0 {
            return Err(io::ErrorKind::InvalidInput.into());
        }
        let (sender, receiver) = mpsc::sync_channel(capacity);
        let receiver = Arc::new(Mutex::new(receiver));
        let handle = Arc::new(handle);
        let mut pool = Self {
            workers: Vec::with_capacity(size),
            sender: Some(sender),
        };
        for i in 0..size {
            let receiver = receiver.clone();
            let handle = handle.clone();
            let worker =
                thread::Builder::new()
                    .name(format!("worker-{i}"))
                    .spawn(move || loop {
                        // 仅领取任务时持锁，执行时其他线程可继续领取。
                        let next = receiver.lock().unwrap().recv();
                        match next {
                            Ok(task) => handle(task),
                            Err(_) => break,
                        }
                    })?;
            pool.workers.push(worker);
        }
        Ok(pool)
    }

    /// 队满时将任务归还给事件循环，避免阻塞其他连接。
    pub fn try_submit(&self, task: T) -> Result<(), T> {
        self.sender
            .as_ref()
            .unwrap()
            .try_send(task)
            .map_err(|err| match err {
                mpsc::TrySendError::Full(task) | mpsc::TrySendError::Disconnected(task) => task,
            })
    }
}

impl<T> Drop for ThreadPool<T> {
    fn drop(&mut self) {
        // 关闭唯一的发送端。接收端会在排空已接受的任务后退出。
        self.sender.take();
        for worker in self.workers.drain(..) {
            let _ = worker.join();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::Duration;

    #[test]
    fn parallel_and_drain() {
        let (tx, rx) = mpsc::channel();
        let (release, blocked) = mpsc::channel();
        let pool = ThreadPool::new(2);
        pool.execute(move || {
            let _ = blocked.recv();
        });
        pool.execute(move || tx.send(42).unwrap());
        let value = rx.recv_timeout(Duration::from_secs(2));
        release.send(()).unwrap();
        assert_eq!(value.unwrap(), 42);
    }

    #[test]
    fn full_returns_task() {
        let (tx, rx) = mpsc::channel();
        let (release, blocked) = mpsc::channel();
        let blocked = Mutex::new(blocked);
        let pool = ThreadPool::with_handler(1, 1, move |n| {
            tx.send(n).unwrap();
            if n == 1 {
                blocked.lock().unwrap().recv().unwrap();
            }
        })
        .unwrap();
        pool.try_submit(1).unwrap();
        assert_eq!(rx.recv().unwrap(), 1);
        pool.try_submit(2).unwrap();
        assert_eq!(pool.try_submit(3), Err(3));
        release.send(()).unwrap();
        drop(pool);
        assert_eq!(rx.recv().unwrap(), 2);
    }
}
