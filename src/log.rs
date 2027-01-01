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

    fn append(&mut self, record: Record) {
        if self.day != record.day || self.lines >= MAX_LINES || self.volume.is_none() {
            if let Err(e) = self.rotate(&record.day) {
                let _ = writeln!(io::stderr(), "Log open failed ({e})");
            }
        }
        let line = record.line.as_bytes();
        if let Some(volume) = self.volume.as_mut() {
            match volume.append(line) {
                Ok(()) => {
                    self.lines += 1;
                    return;
                }
                Err((e, partial)) => {
                    let errno = e.raw_os_error().unwrap_or(0);
                    if partial || (errno == libc::EFBIG && volume.end.unwrap_or_default() > 0) {
                        self.lines = MAX_LINES;
                    }
                    let _ = writeln!(
                        io::stderr(),
                        "Log write failed (errno={errno}, partial={partial}), replaying to stderr"
                    );
                    self.volume = None;
                }
            }
        }
        let _ = io::stderr().write_all(line);
    }
}

enum Message {
    Line(Record),
    Flush(mpsc::Sender<()>),
}

pub struct Logger {
    writer: Option<Mutex<Writer>>,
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
        if let Err(e) = writer.rotate(&timestamp().0) {
            let _ = writeln!(io::stderr(), "Log open failed ({e})");
        }
        if asynchronous {
            let (tx, rx) = mpsc::sync_channel(800);
            logger.queue = Some(tx);
            logger.worker = Some(thread::Builder::new().name("log".into()).spawn(move || {
                for msg in rx {
                    match msg {
                        Message::Line(record) => writer.append(record),
                        Message::Flush(done) => {
                            let _ = done.send(());
                        }
                    }
                }
            })?);
        } else {
            logger.writer = Some(Mutex::new(writer));
        }
        Ok(logger)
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
        if let Some(queue) = &self.queue {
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
