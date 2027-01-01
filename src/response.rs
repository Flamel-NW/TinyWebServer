use nix::errno::Errno;
use nix::fcntl::{openat, OFlag};
use nix::sys::sendfile::sendfile;
use nix::sys::stat::Mode;
use socket2::SockRef;
use std::fs::{File, OpenOptions};
use std::io::{self, Read, Write};
use std::net::TcpStream;
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::Path;

use crate::request::Error;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Status {
    BadRequest,
    Forbidden,
    NotFound,
    PayloadTooLarge,
    ExpectationFailed,
    HeadersTooLarge,
    Internal,
    Unavailable,
}

impl From<Error> for Status {
    fn from(e: Error) -> Self {
        match e {
            Error::BadRequest => Self::BadRequest,
            Error::BodyTooLarge => Self::PayloadTooLarge,
            Error::HeadersTooLarge => Self::HeadersTooLarge,
            Error::ExpectationFailed => Self::ExpectationFailed,
        }
    }
}

impl Status {
    fn text(self) -> &'static str {
        match self {
            Self::BadRequest => "400 Bad Request",
            Self::Forbidden => "403 Forbidden",
            Self::NotFound => "404 Not Found",
            Self::PayloadTooLarge => "413 Payload Too Large",
            Self::ExpectationFailed => "417 Expectation Failed",
            Self::HeadersTooLarge => "431 Request Header Fields Too Large",
            Self::Internal => "500 Internal Server Error",
            Self::Unavailable => "503 Service Unavailable",
        }
    }
}

fn mime(path: &[u8]) -> &'static str {
    let Some(dot) = path.iter().rposition(|b| *b == b'.') else {
        return "application/octet-stream";
    };
    match path[dot + 1..].to_ascii_lowercase().as_slice() {
        b"html" | b"htm" => "text/html; charset=utf-8",
        b"css" => "text/css; charset=utf-8",
        b"js" => "text/javascript; charset=utf-8",
        b"txt" => "text/plain; charset=utf-8",
        b"json" => "application/json",
        b"jpg" | b"jpeg" => "image/jpeg",
        b"png" => "image/png",
        b"gif" => "image/gif",
        b"ico" => "image/x-icon",
        b"mp4" => "video/mp4",
        _ => "application/octet-stream",
    }
}

pub struct Site(File);

impl Site {
    pub fn open(path: &Path) -> io::Result<Self> {
        OpenOptions::new()
            .read(true)
            .custom_flags(OFlag::O_DIRECTORY.bits())
            .open(path)
            .map(Self)
    }

    // 逐级打开并持有目录描述符，权限检查和发送始终使用同一文件。
    fn lookup(&self, path: &[u8]) -> Result<File, Status> {
        let path = path.strip_prefix(b"/").ok_or(Status::Forbidden)?;
        let mut parts = path.split(|b| *b == b'/').peekable();
        let mut parent = None;
        while let Some(part) = parts.next() {
            if matches!(part, b"" | b"." | b"..") {
                return Err(Status::Forbidden);
            }
            let mut flags =
                OFlag::O_RDONLY | OFlag::O_CLOEXEC | OFlag::O_NOFOLLOW | OFlag::O_NONBLOCK;
            if parts.peek().is_some() {
                flags |= OFlag::O_DIRECTORY;
            }
            let fd = openat(
                parent.as_ref().unwrap_or(&self.0),
                part,
                flags,
                Mode::empty(),
            )
            .map_err(|e| match e {
                Errno::ENOENT | Errno::ENOTDIR => Status::NotFound,
                Errno::EACCES | Errno::EPERM | Errno::ELOOP => Status::Forbidden,
                Errno::ENAMETOOLONG => Status::BadRequest,
                _ => Status::Internal,
            })?;
            parent = Some(File::from(fd));
        }
        parent.ok_or(Status::Forbidden)
    }

    pub fn serve(&self, path: &[u8], keep_alive: bool) -> Result<Response, Status> {
        let mut file = self.lookup(path)?;
        let metadata = file.metadata().map_err(|_| Status::Internal)?;
        if !metadata.is_file() || metadata.mode() & 0o004 == 0 {
            return Err(Status::Forbidden);
        }
        let len = usize::try_from(metadata.len()).map_err(|_| Status::Internal)?;
        let mut response = Response::new("200 OK", mime(path), len, keep_alive);
        if len <= 4096 {
            let start = response.buffer.len();
            response.buffer.resize(start + len, 0);
            file.read_exact(&mut response.buffer[start..])
                .map_err(|_| Status::Internal)?;
        } else {
            response.file = Some((file, len));
        }
        Ok(response)
    }
}

#[derive(Default)]
pub struct Response {
    buffer: Vec<u8>,
    sent: usize,
    file: Option<(File, usize)>,
}

impl Response {
    fn new(status: &str, mime: &str, length: usize, keep_alive: bool) -> Self {
        let connection = if keep_alive { "keep-alive" } else { "close" };
        let header = format!("HTTP/1.1 {status}\r\nContent-Length: {length}\r\nContent-Type: {mime}\r\nConnection: {connection}\r\n\r\n");
        Self {
            buffer: header.into_bytes(),
            ..Self::default()
        }
    }

    pub fn error(status: Status, keep_alive: bool) -> Self {
        let text = status.text();
        let mut response = Self::new(
            text,
            "text/plain; charset=utf-8",
            text.len() + 1,
            keep_alive,
        );
        response.buffer.extend_from_slice(text.as_bytes());
        response.buffer.push(b'\n');
        response
    }

    pub fn interim() -> Self {
        Self {
            buffer: b"HTTP/1.1 100 Continue\r\n\r\n".to_vec(),
            ..Self::default()
        }
    }

    pub fn busy() -> Self {
        Self { buffer: b"HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".to_vec(), ..Self::default() }
    }

    pub fn pending(&self) -> bool {
        self.sent < self.buffer.len() || self.file.is_some()
    }

    /// 头部、小文件和大文件均保留短写进度。队满回退时最多推进一次系统调用。
    pub fn write(&mut self, mut socket: &TcpStream, single: bool) -> io::Result<()> {
        while self.pending() {
            let sending_header = self.sent < self.buffer.len();
            let result = if sending_header && self.file.is_some() {
                // 紧接着用 sendfile 发送正文，避免小响应头单独发包后正文等待延迟 ACK。
                SockRef::from(socket).send_with_flags(
                    &self.buffer[self.sent..],
                    nix::libc::MSG_MORE | nix::libc::MSG_NOSIGNAL,
                )
            } else if sending_header {
                socket.write(&self.buffer[self.sent..])
            } else {
                let (file, left) = self.file.as_ref().unwrap();
                sendfile(socket, file, None, *left).map_err(io::Error::from)
            };
            match result {
                Ok(0) => return Err(io::ErrorKind::WriteZero.into()),
                Ok(n) if sending_header => self.sent += n,
                Ok(n) => {
                    let (_, left) = self.file.as_mut().unwrap();
                    *left -= n;
                    if *left == 0 {
                        self.file = None;
                    }
                }
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                Err(e) => return Err(e),
            }
            if single {
                break;
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::net::TcpListener;

    #[test]
    fn site_files() {
        let site = Site::open(Path::new("root")).unwrap();
        for path in ["/../hello.html", "//judge.html", "/./log.html"] {
            assert_eq!(
                site.serve(path.as_bytes(), true).err(),
                Some(Status::Forbidden)
            );
        }
        assert_eq!(site.serve(b"/missing", true).err(), Some(Status::NotFound));
        let response = site.serve(b"/judge.html", true).unwrap();
        assert!(response
            .buffer
            .ends_with(include_bytes!("../root/judge.html")));
        assert!(response.file.is_none());
    }

    #[test]
    fn resume_interim_after_partial_write() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let mut client = TcpStream::connect(listener.local_addr().unwrap()).unwrap();
        let (mut server, _) = listener.accept().unwrap();
        let mut reply = Response::interim();
        // 先写出部分状态行，下一次写必须从原偏移恢复。
        server.write_all(&reply.buffer[..9]).unwrap();
        reply.sent = 9;
        reply.write(&server, true).unwrap();
        assert!(!reply.pending());
        drop(server);
        let mut bytes = Vec::new();
        client.read_to_end(&mut bytes).unwrap();
        assert_eq!(bytes, b"HTTP/1.1 100 Continue\r\n\r\n");
    }

    #[test]
    fn sendfile_resumes_after_would_block() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let mut client = TcpStream::connect(listener.local_addr().unwrap()).unwrap();
        let (server, _) = listener.accept().unwrap();
        SockRef::from(&server).set_send_buffer_size(8192).unwrap();
        server.set_nonblocking(true).unwrap();
        let site = Site::open(Path::new("root")).unwrap();
        let mut reply = site.serve(b"/xxx.jpg", false).unwrap();
        let mut expected = reply.buffer.clone();
        let image = std::fs::read("root/xxx.jpg").unwrap();

        // 客户端暂不读取，正文远大于 TCP 缓冲区。多次写入直到内核返回 WouldBlock。
        reply.write(&server, false).unwrap();
        let (_, left) = reply.file.as_ref().unwrap();
        assert!(*left > 0 && *left < image.len());
        expected.extend_from_slice(&image);

        server.set_nonblocking(false).unwrap();
        SockRef::from(&server)
            .set_send_buffer_size(512 * 1024)
            .unwrap();
        server
            .set_write_timeout(Some(std::time::Duration::from_secs(5)))
            .unwrap();
        let reader = std::thread::spawn(move || {
            let mut bytes = Vec::new();
            client.read_to_end(&mut bytes).unwrap();
            bytes
        });
        reply.write(&server, false).unwrap();
        assert!(!reply.pending());
        drop(server);
        assert!(reader.join().unwrap() == expected);
    }

    #[test]
    fn resume_large_file_after_header() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let mut client = TcpStream::connect(listener.local_addr().unwrap()).unwrap();
        let (server, _) = listener.accept().unwrap();
        let site = Site::open(Path::new("root")).unwrap();
        let mut reply = site.serve(b"/favicon.ico", false).unwrap();
        reply.write(&server, true).unwrap();
        assert!(reply.pending());
        reply.write(&server, true).unwrap();
        assert!(!reply.pending());
        drop(server);
        let mut bytes = Vec::new();
        client.read_to_end(&mut bytes).unwrap();
        assert!(bytes.ends_with(include_bytes!("../root/favicon.ico")));
    }
}
