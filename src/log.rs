use nix::libc;
use std::fs::{File, OpenOptions, TryLockError};
use std::io::{self, Seek, Write};
use std::os::unix::fs::{FileExt, MetadataExt, OpenOptionsExt};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

const MAX_BYTES: usize = 2000;
const MAX_LINES: usize = 800_000;

struct Record {
    day: String,
    line: String,
}

fn timestamp() -> (String, String) {
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default();
    let seconds = now.as_secs() as libc::time_t;
    let mut local = std::mem::MaybeUninit::<libc::tm>::uninit();
    // SAFETY: localtime_r 在成功时填充完整的 tm，返回空指针时不读取它。
    let local = unsafe {
        if libc::localtime_r(&seconds, local.as_mut_ptr()).is_null() {
            return ("unknown".into(), seconds.to_string());
        }
        local.assume_init()
    };
    let date = format!(
        "{:04}-{:02}-{:02}",
        local.tm_year + 1900,
        local.tm_mon + 1,
        local.tm_mday
    );
    let time = format!(
        "{date} {:02}:{:02}:{:02}.{:06}",
        local.tm_hour,
        local.tm_min,
        local.tm_sec,
        now.subsec_micros()
    );
    (date.replace('-', "_"), time)
}

impl Record {
    fn error(message: &str) -> Self {
        let (day, time) = timestamp();
        let mut line = format!(
            "{time} [error]: {}",
            message.replace(['\n', '\r', '\0'], " ")
        );
        if line.len() >= MAX_BYTES {
            const MARK: &str = "[truncated]";
            let mut end = MAX_BYTES - 1 - MARK.len();
            while !line.is_char_boundary(end) {
                end -= 1;
            }
            line.truncate(end);
            line.push_str(MARK);
        }
        line.push('\n');
        Self { day, line }
    }
}

struct Volume {
    file: File,
    end: Option<u64>,
}

impl Volume {
    fn open(path: &Path) -> io::Result<Option<Self>> {
        let mut file = OpenOptions::new()
            .append(true)
            .create(true)
            .mode(0o644)
            .custom_flags(libc::O_NOFOLLOW)
            .open(path)?;
        let meta = file.metadata()?;
        if !meta.is_file() {
            return Ok(Some(Self { file, end: None }));
        }
        match file.try_lock() {
            Ok(()) => (),
            Err(TryLockError::WouldBlock) => return Ok(None),
            Err(TryLockError::Error(e)) => return Err(e),
        }
        let end = file.seek(io::SeekFrom::End(0))?;
        if end != 0 {
            let reader = match OpenOptions::new()
                .read(true)
                .custom_flags(libc::O_NONBLOCK | libc::O_NOFOLLOW)
                .open(path)
            {
                Ok(f) => f,
                Err(e) if e.kind() == io::ErrorKind::PermissionDenied => return Ok(None),
                Err(e) => return Err(e),
            };
            let source = reader.metadata()?;
            if (source.dev(), source.ino(), source.len()) != (meta.dev(), meta.ino(), end) {
                return Err(io::Error::other("日志文件已改变"));
            }
            let mut tail = [0];
            reader.read_exact_at(&mut tail, end - 1)?;
            if tail != *b"\n" {
                return Ok(None);
            }
        }
        Ok(Some(Self {
            file,
            end: Some(end),
        }))
    }

    fn rollback(&mut self, written: u64) -> bool {
        let Some(start) = self.end else { return false };
        let Ok(meta) = self.file.metadata() else {
            return false;
        };
        meta.nlink() == 1
            && meta.len() == start + written
            && self.file.stream_position().ok() == Some(meta.len())
            && self.file.set_len(start).is_ok()
    }

    fn append(&mut self, mut bytes: &[u8]) -> Result<(), (io::Error, bool)> {
        let mut written = 0;
        while !bytes.is_empty() {
            let error = match self.file.write(bytes) {
                Ok(0) => io::ErrorKind::WriteZero.into(),
                Ok(n) => {
                    written += n as u64;
                    bytes = &bytes[n..];
                    continue;
                }
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => e,
            };
            let partial = written > 0 && !self.rollback(written);
            return Err((error, partial));
        }
        if let Some(end) = &mut self.end {
            *end += written;
        }
        Ok(())
    }
}

#[derive(Default)]
struct Writer {
    directory: PathBuf,
    day: String,
    part: usize,
    lines: usize,
    volume: Option<Volume>,
    reported_failure: bool,
}

impl Writer {
    fn rotate(&mut self, day: &str) -> io::Result<()> {
        let mut part = if day == self.day {
            self.part + usize::from(self.lines >= MAX_LINES)
        } else {
            0
        };
        loop {
            let suffix = if part == 0 {
                String::new()
            } else {
                format!(".{part}")
            };
            let path = self.directory.join(format!("{day}_ServerLog{suffix}"));
            if let Some(volume) = Volume::open(&path)? {
                self.volume = Some(volume);
                if day != self.day || part != self.part {
                    self.lines = 0;
                }
                self.day = day.into();
                self.part = part;
                return Ok(());
            }
            part += 1;
        }
    }

    fn prepare(&mut self, day: &str, errors: &mut impl Write) -> bool {
        if self.day == day && self.lines < MAX_LINES && self.volume.is_some() {
            return true;
        }
        if let Err(e) = self.rotate(day) {
            if !self.reported_failure {
                let _ = writeln!(errors, "Log open failed ({e})");
            }
            self.reported_failure = true;
            return false;
        }
        true
    }

    fn append(&mut self, record: Record) {
        self.append_with_fallback(record, &mut io::stderr());
    }

    fn append_with_fallback(&mut self, record: Record, errors: &mut impl Write) {
        let ready = self.prepare(&record.day, errors);
        let line = record.line.as_bytes();
        if let Some(volume) = self.volume.as_mut() {
            match volume.append(line) {
                Ok(()) => {
                    self.lines += 1;
                    // 轮转失败后写入旧卷不代表新卷已恢复。
                    if ready {
                        self.reported_failure = false;
                    }
                    return;
                }
                Err((e, partial)) => {
                    let errno = e.raw_os_error().unwrap_or(0);
                    if partial || (errno == libc::EFBIG && volume.end.unwrap_or_default() > 0) {
                        self.lines = MAX_LINES;
                    }
                    if !self.reported_failure || partial {
                        let _ = writeln!(
                            errors,
                            "Log write failed (errno={errno}, partial={partial}), replaying to stderr"
                        );
                    }
                    self.reported_failure = true;
                    self.volume = None;
                }
            }
        }
        let _ = errors.write_all(line);
    }
}

enum Message {
    Line(Record),
    Flush(mpsc::Sender<()>),
}

pub struct Logger {
    writer: Option<Arc<Mutex<Writer>>>,
    queue: Option<mpsc::SyncSender<Message>>,
    worker: Option<JoinHandle<()>>,
    waits: AtomicUsize,
}

impl Logger {
    pub fn new(disabled: bool, asynchronous: bool) -> io::Result<Self> {
        let mut logger = Self {
            writer: None,
            queue: None,
            worker: None,
            waits: AtomicUsize::new(0),
        };
        if disabled {
            return Ok(logger);
        }
        let mut writer = Writer::default();
        writer.prepare(&timestamp().0, &mut io::stderr());
        logger.writer = Some(Arc::new(Mutex::new(writer)));
        if asynchronous {
            logger.start_async(|run| thread::Builder::new().name("log".into()).spawn(run));
        }
        Ok(logger)
    }

    fn start_async(
        &mut self,
        spawn: impl FnOnce(Box<dyn FnOnce() + Send>) -> io::Result<JoinHandle<()>>,
    ) {
        // 线程创建成功才交出已打开的分卷，失败时继续使用原文件和锁。
        let writer = self.writer.as_ref().unwrap().clone();
        let (tx, rx) = mpsc::sync_channel(800);
        let worker = spawn(Box::new(move || {
            let mut writer = writer.lock().unwrap();
            for msg in rx {
                match msg {
                    Message::Line(record) => writer.append(record),
                    Message::Flush(done) => {
                        let _ = done.send(());
                    }
                }
            }
        }));
        match worker {
            Ok(worker) => {
                self.writer = None;
                self.queue = Some(tx);
                self.worker = Some(worker);
            }
            Err(e) => {
                let _ = writeln!(
                    io::stderr(),
                    "Cannot start log writer ({e}), using synchronous logging"
                );
            }
        }
    }

    pub fn error(&self, message: &str) {
        if let Some(writer) = &self.writer {
            writer.lock().unwrap().append(Record::error(message));
        } else if let Some(queue) = &self.queue {
            let record = Message::Line(Record::error(message));
            if let Err(mpsc::TrySendError::Full(msg)) = queue.try_send(record) {
                self.waits.fetch_add(1, Ordering::Relaxed);
                let _ = queue.send(msg);
            }
        }
    }

    pub fn flush(&self) {
        if let Some(writer) = &self.writer {
            // 同步写直接使用系统调用，等待持锁的写入结束即可。
            drop(writer.lock().unwrap());
        } else if let Some(queue) = &self.queue {
            let (tx, rx) = mpsc::channel();
            if queue.send(Message::Flush(tx)).is_ok() {
                let _ = rx.recv();
            }
        }
    }
}

impl Drop for Logger {
    fn drop(&mut self) {
        self.queue.take();
        if let Some(worker) = self.worker.take() {
            let _ = worker.join();
        }
        let waits = self.waits.load(Ordering::Relaxed);
        if waits > 0 {
            let _ = writeln!(io::stderr(), "Async log queue full waits={waits}");
        }
    }
}

#[derive(Clone, Copy, Default)]
struct Snapshot {
    total: usize,
    error: i32,
    delay: u128,
    time: u128,
}

/// 事件循环仅更新最近一次错误。由独立线程合并上报，日志背压不会阻止接入重试。
pub struct ListenerLog {
    latest: Arc<Mutex<Snapshot>>,
    wake: Option<mpsc::SyncSender<()>>,
    worker: Option<JoinHandle<()>>,
}

impl ListenerLog {
    pub fn new(logger: Arc<Logger>) -> io::Result<Self> {
        let latest = Arc::new(Mutex::new(Snapshot::default()));
        let snapshot = latest.clone();
        let (tx, rx) = mpsc::sync_channel(1);
        let worker = thread::Builder::new().name("listener-log".into()).spawn(move || {
            let mut reported = 0;
            for () in rx {
                let Snapshot { total, error, delay, time } = *snapshot.lock().unwrap();
                if total == reported { continue; }
                let count = total - reported;
                logger.error(&format!("Listener error {error}, retry in {delay} ms, count={count} total={total} last_unix_ms={time}"));
                reported = total;
            }
        })?;
        Ok(Self {
            latest,
            wake: Some(tx),
            worker: Some(worker),
        })
    }

    pub fn record(&self, error: i32, delay: Duration) {
        let time = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_millis();
        let mut snapshot = self.latest.lock().unwrap();
        *snapshot = Snapshot {
            total: snapshot.total + 1,
            error,
            delay: delay.as_millis(),
            time,
        };
        let _ = self.wake.as_ref().unwrap().try_send(());
    }
}

impl Drop for ListenerLog {
    fn drop(&mut self) {
        self.wake.take();
        if let Some(worker) = self.worker.take() {
            let _ = worker.join();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sync_flush_waits_for_writer() {
        let mut logger = Logger::new(true, false).unwrap();
        logger.writer = Some(Arc::new(Mutex::new(Writer::default())));
        let guard = logger.writer.as_ref().unwrap().lock().unwrap();
        let (started, start) = mpsc::channel();
        let (finished, finish) = mpsc::channel();
        thread::scope(|scope| {
            scope.spawn(|| {
                started.send(()).unwrap();
                logger.flush();
                finished.send(()).unwrap();
            });
            start.recv().unwrap();
            let early = finish.recv_timeout(Duration::from_millis(50));
            drop(guard);
            assert_eq!(early, Err(mpsc::RecvTimeoutError::Timeout));
            finish.recv_timeout(Duration::from_secs(2)).unwrap();
        });
    }

    #[test]
    fn failed_spawn_keeps_sync_writer() {
        let directory = std::env::temp_dir().join(format!("tws-log-spawn-{}", std::process::id()));
        std::fs::create_dir(&directory).unwrap();
        let mut logger = Logger::new(true, false).unwrap();
        let mut writer = Writer {
            directory: directory.clone(),
            ..Writer::default()
        };
        writer.rotate(&timestamp().0).unwrap();
        logger.writer = Some(Arc::new(Mutex::new(writer)));
        logger.start_async(|_| Err(io::Error::from_raw_os_error(libc::EAGAIN)));
        assert!(logger.queue.is_none() && logger.worker.is_none());
        logger.error("fallback");
        let day = logger.writer.as_ref().unwrap().lock().unwrap().day.clone();
        let file = directory.join(format!("{day}_ServerLog"));
        assert!(std::fs::read_to_string(file)
            .unwrap()
            .ends_with("fallback\n"));
        drop(logger);
        std::fs::remove_dir_all(directory).unwrap();
    }

    #[test]
    fn report_once_per_failure_and_replay_every_record() {
        let directory =
            std::env::temp_dir().join(format!("tws-log-failure-{}", std::process::id()));
        let mut writer = Writer {
            directory: directory.clone(),
            ..Writer::default()
        };
        let mut errors = Vec::new();
        let record = || Record {
            day: "2026_01_01".into(),
            line: "entry\n".into(),
        };
        // 首次打开失败，重试期间每条记录仍完整送到备用流。
        assert!(!writer.prepare(&record().day, &mut errors));
        for _ in 0..2 {
            writer.append_with_fallback(record(), &mut errors);
        }
        std::fs::create_dir(&directory).unwrap();
        writer.append_with_fallback(record(), &mut errors);
        let base = directory.join("2026_01_01_ServerLog");
        // 用只读文件描述符稳定模拟写入失败。
        for _ in 0..2 {
            writer.volume = Some(Volume {
                file: File::open(&base).unwrap(),
                end: Some(0),
            });
            writer.append_with_fallback(record(), &mut errors);
        }
        writer.append_with_fallback(record(), &mut errors);
        writer.lines = MAX_LINES;
        let next = directory.join("2026_01_01_ServerLog.1");
        std::fs::create_dir(&next).unwrap();
        for _ in 0..2 {
            writer.append_with_fallback(record(), &mut errors);
        }
        std::fs::remove_dir(&next).unwrap();
        writer.append_with_fallback(record(), &mut errors);
        let errors = String::from_utf8(errors).unwrap();
        assert_eq!(errors.matches("Log open failed").count(), 2);
        assert_eq!(errors.matches("Log write failed").count(), 1);
        assert_eq!(errors.matches("entry\n").count(), 4);
        assert_eq!(std::fs::read_to_string(base).unwrap(), "entry\n".repeat(4));
        assert_eq!(std::fs::read_to_string(next).unwrap(), "entry\n");
        std::fs::remove_dir_all(directory).unwrap();
    }

    #[test]
    fn truncate_at_codepoint() {
        let exact = MAX_BYTES - Record::error("").line.len();
        let line = Record::error(&"a".repeat(exact)).line;
        assert_eq!(line.len(), MAX_BYTES);
        assert!(!line.contains("[truncated]"));
        let line = Record::error(&"中\n".repeat(MAX_BYTES)).line;
        assert!(line.len() <= MAX_BYTES && line.ends_with("[truncated]\n"));
        assert_eq!(line.lines().count(), 1);
    }

    #[test]
    fn skip_partial_and_locked_volumes() {
        let directory = std::env::temp_dir().join(format!("tws-log-test-{}", std::process::id()));
        std::fs::create_dir(&directory).unwrap();
        let mut first = Writer {
            directory: directory.clone(),
            ..Writer::default()
        };
        let mut second = Writer {
            directory: directory.clone(),
            ..Writer::default()
        };
        let day = timestamp().0;
        let base = directory.join(format!("{day}_ServerLog"));
        std::fs::write(&base, b"partial").unwrap();
        first.rotate(&day).unwrap();
        second.rotate(&day).unwrap();
        assert_eq!((first.part, second.part), (1, 2));
        second.lines = MAX_LINES;
        second.append(Record::error("test"));
        assert_eq!(second.part, 3);
        assert_eq!(std::fs::read(base).unwrap(), b"partial");
        std::fs::remove_dir_all(directory).unwrap();
    }
}
