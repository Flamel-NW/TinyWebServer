use std::collections::VecDeque;
use std::io;
use std::sync::{mpsc, Arc, Condvar, Mutex, OnceLock};
use std::thread::{self, JoinHandle};

type Job = Box<dyn FnOnce() + Send>;

struct State<T> {
    tasks: VecDeque<T>,
    closed: bool,
}

// Reactor 的读写由工作线程执行。各线程独立等待任务，避免在阻塞接收时
// 持有唯一接收端的互斥锁，让一批就绪连接可以同时唤醒多个工作线程。
struct ReadyQueue<T> {
    state: Mutex<State<T>>,
    capacity: usize,
    ready: Condvar,
    // 只有阻塞式 execute 才需要等待空间。事件循环仅使用 try_submit。
    space: OnceLock<Condvar>,
}

impl<T> ReadyQueue<T> {
    fn push(&self, task: T, wait: bool) -> Result<(), T> {
        let mut state = self.state.lock().unwrap();
        while wait && !state.closed && state.tasks.len() == self.capacity {
            state = self.space.get_or_init(Condvar::new).wait(state).unwrap();
        }
        if state.closed || state.tasks.len() == self.capacity {
            return Err(task);
        }
        state.tasks.push_back(task);
        drop(state);
        self.ready.notify_one();
        Ok(())
    }

    fn pop(&self) -> Option<T> {
        let mut state = self.state.lock().unwrap();
        while state.tasks.is_empty() && !state.closed {
            state = self.ready.wait(state).unwrap();
        }
        let task = state.tasks.pop_front();
        drop(state);
        if let Some(space) = self.space.get() {
            space.notify_one();
        }
        task
    }

    fn close(&self, cancel: bool) {
        let mut state = self.state.lock().unwrap();
        state.closed = true;
        let cancelled = cancel.then(|| std::mem::take(&mut state.tasks));
        drop(state);
        self.ready.notify_all();
        if let Some(space) = self.space.get() {
            space.notify_all();
        }
        drop(cancelled);
    }
}

// 工作线程共享同一个接收端。即使最后一个线程异常退出，也不能继续接收任务。
struct Receiver<T>(Arc<ReadyQueue<T>>);

impl<T> Drop for Receiver<T> {
    fn drop(&mut self) {
        self.0.close(true);
    }
}

enum Sender<T> {
    Channel(mpsc::SyncSender<T>),
    Shared(Arc<ReadyQueue<T>>),
}

pub struct ThreadPool<T = Job> {
    workers: Vec<JoinHandle<()>>,
    sender: Option<Sender<T>>,
}

impl ThreadPool {
    pub fn new(size: usize) -> Self {
        Self::with_handler(size, 10_000, |job: Job| job()).expect("无法创建工作线程")
    }

    pub fn execute(&self, f: impl FnOnce() + Send + 'static) {
        let job: Job = Box::new(f);
        let accepted = match self.sender.as_ref().unwrap() {
            Sender::Channel(tx) => tx.send(job).is_ok(),
            Sender::Shared(queue) => queue.push(job, true).is_ok(),
        };
        assert!(accepted, "线程池已关闭");
    }
}

impl<T: Send + 'static> ThreadPool<T> {
    pub fn with_handler(
        size: usize,
        capacity: usize,
        handle: impl Fn(T) + Send + Sync + 'static,
    ) -> io::Result<Self> {
        Self::build(size, capacity, false, handle)
    }

    pub(crate) fn build(
        size: usize,
        capacity: usize,
        parallel_wait: bool,
        handle: impl Fn(T) + Send + Sync + 'static,
    ) -> io::Result<Self> {
        if size == 0 || capacity == 0 {
            return Err(io::ErrorKind::InvalidInput.into());
        }
        if parallel_wait {
            let queue = Arc::new(ReadyQueue {
                state: Mutex::new(State {
                    tasks: VecDeque::new(),
                    closed: false,
                }),
                capacity,
                ready: Condvar::new(),
                space: OnceLock::new(),
            });
            let rx = Receiver(queue.clone());
            Self::spawn(size, Sender::Shared(queue), move || rx.0.pop(), handle)
        } else {
            // Proactor 由事件循环完成读写，串行领取能减少短任务的唤醒开销。
            let (tx, rx) = mpsc::sync_channel(capacity);
            let rx = Mutex::new(rx);
            Self::spawn(
                size,
                Sender::Channel(tx),
                move || rx.lock().unwrap().recv().ok(),
                handle,
            )
        }
    }

    fn spawn(
        size: usize,
        sender: Sender<T>,
        next: impl Fn() -> Option<T> + Send + Sync + 'static,
        handle: impl Fn(T) + Send + Sync + 'static,
    ) -> io::Result<Self> {
        let next = Arc::new(next);
        let handle = Arc::new(handle);
        let mut pool = Self {
            workers: Vec::with_capacity(size),
            sender: Some(sender),
        };
        for i in 0..size {
            let next = next.clone();
            let handle = handle.clone();
            let worker = thread::Builder::new()
                .name(format!("worker-{i}"))
                .spawn(move || {
                    // next 返回时已释放队列锁。任一工作线程创建失败均由 Drop 收回已有线程。
                    while let Some(task) = next() {
                        handle(task);
                    }
                })?;
            pool.workers.push(worker);
        }
        Ok(pool)
    }

    /// 队满时将任务归还给事件循环，避免阻塞其他连接。
    pub fn try_submit(&self, task: T) -> Result<(), T> {
        match self.sender.as_ref().unwrap() {
            Sender::Channel(tx) => tx.try_send(task).map_err(|err| match err {
                mpsc::TrySendError::Full(task) | mpsc::TrySendError::Disconnected(task) => task,
            }),
            Sender::Shared(queue) => queue.push(task, false),
        }
    }

    /// 结束网络排空时直接释放共享队列。通道中和已领取的任务仍会检查各自的取消标志。
    pub(crate) fn cancel_pending(&self) {
        if let Some(Sender::Shared(queue)) = &self.sender {
            queue.close(true);
        }
    }
}

impl<T> Drop for ThreadPool<T> {
    fn drop(&mut self) {
        if let Some(Sender::Shared(queue)) = self.sender.take() {
            queue.close(false);
        }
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
        for parallel_wait in [false, true] {
            check_parallel(parallel_wait);
        }
    }

    fn check_parallel(parallel_wait: bool) {
        let (tx, rx) = mpsc::channel();
        let (release, blocked) = mpsc::channel();
        let pool = ThreadPool::build(2, 2, parallel_wait, |job: Job| job()).unwrap();
        pool.execute(move || {
            let _ = blocked.recv();
        });
        pool.execute(move || tx.send(42).unwrap());
        let value = rx.recv_timeout(Duration::from_secs(2));
        release.send(()).unwrap();
        assert_eq!(value.unwrap(), 42);
    }

    #[test]
    fn full_returns_task_and_drop_drains_fifo() {
        for parallel_wait in [false, true] {
            check_full(parallel_wait, false);
        }
    }

    #[test]
    fn cancel_releases_queued_tasks_and_joins_running_worker() {
        check_full(true, true);
    }

    #[test]
    fn disconnected_pool_returns_task() {
        for parallel_wait in [false, true] {
            let mut pool =
                ThreadPool::build(1, 1, parallel_wait, |_| panic!("worker exit")).unwrap();
            pool.try_submit(1).unwrap();
            assert!(pool.workers.pop().unwrap().join().is_err());
            assert_eq!(pool.try_submit(2), Err(2));
        }
    }

    fn check_full(parallel_wait: bool, cancel: bool) {
        let (tx, rx) = mpsc::channel();
        let (release, blocked) = mpsc::channel();
        let blocked = Mutex::new(blocked);
        let pool = ThreadPool::build(1, 2, parallel_wait, move |n| {
            tx.send(n).unwrap();
            if n == 1 {
                blocked
                    .lock()
                    .unwrap()
                    .recv_timeout(Duration::from_secs(3))
                    .unwrap();
                tx.send(10).unwrap();
            }
        })
        .unwrap();
        pool.try_submit(1).unwrap();
        assert_eq!(rx.recv().unwrap(), 1);
        pool.try_submit(2).unwrap();
        pool.try_submit(3).unwrap();
        assert_eq!(pool.try_submit(4), Err(4));
        if cancel {
            pool.cancel_pending();
            assert_eq!(pool.try_submit(5), Err(5));
        }
        release.send(()).unwrap();
        drop(pool);
        let expected = if cancel { vec![10] } else { vec![10, 2, 3] };
        assert_eq!(rx.into_iter().collect::<Vec<_>>(), expected);
    }
}
