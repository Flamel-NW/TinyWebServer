use super::App;
use crate::db::Failure;
use crate::request::{Parse, Request, INPUT_LIMIT};
use crate::response::{Response, Status};
use std::io::{self, Read};
use std::net::TcpStream;
use zeroize::{Zeroize, Zeroizing};

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(super) enum Action {
    Read,
    Process,
    Write,
    Finish,
    Close,
}

#[derive(Default)]
pub(super) struct Http {
    input: Zeroizing<Vec<u8>>,
    request: Request,
    response: Response,
    eof: bool,
    interim: bool,
    keep_alive: bool,
    pub sent_response: bool,
    pub rejected_early: bool,
}

impl Http {
    pub fn read(&mut self, mut socket: &TcpStream, drain: bool) -> Action {
        let mut buf = [0; 4096];
        while self.input.len() < INPUT_LIMIT {
            let size = buf.len().min(INPUT_LIMIT - self.input.len());
            match socket.read(&mut buf[..size]) {
                Ok(0) => {
                    self.eof = true;
                    break;
                }
                Ok(n) => {
                    self.input.extend_from_slice(&buf[..n]);
                    if !drain {
                        break;
                    }
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(_) => return Action::Close,
            }
        }
        if self.eof && self.input.is_empty() {
            Action::Close
        } else {
            Action::Process
        }
    }

    pub fn process(&mut self, app: &App) -> Action {
        self.keep_alive = false;
        self.response = match self.request.parse(&self.input) {
            Err(e) => {
                self.rejected_early = !self.eof;
                Response::error(e.into(), false)
            }
            Ok(Parse::Incomplete | Parse::Continue) if self.eof => {
                Response::error(Status::BadRequest, false)
            }
            Ok(Parse::Incomplete) => return Action::Read,
            Ok(Parse::Continue) => {
                self.interim = true;
                Response::interim()
            }
            Ok(Parse::Ready) => {
                let request = std::mem::take(&mut self.request);
                let used = request.size();
                let page = route(&request, &mut self.input[..used], app);
                // 同一次 read 可能包含后续流水线请求，仅移走完整的这一条。
                let left = self.input.len() - used;
                self.input.copy_within(used.., 0);
                self.input[left..].zeroize();
                self.input.truncate(left);
                self.keep_alive =
                    request.keep_alive() && (!self.eof || left > 0) && app.deadline.get().is_none();
                page.and_then(|path| app.site.serve(path, self.keep_alive))
                    .unwrap_or_else(|e| Response::error(e, self.keep_alive))
            }
        };
        Action::Write
    }

    pub fn busy(&mut self) {
        self.rejected_early = true;
        self.keep_alive = false;
        self.response = Response::busy();
    }

    pub fn writing(&self) -> bool {
        self.response.pending()
    }

    pub fn write(&mut self, socket: &TcpStream, single: bool) -> Action {
        if self.response.write(socket, single).is_err() {
            return Action::Close;
        }
        if self.writing() {
            return Action::Write;
        }
        if self.interim {
            self.interim = false;
            return Action::Read;
        }
        self.sent_response = true;
        if !self.keep_alive {
            Action::Finish
        } else if self.input.is_empty() {
            Action::Read
        } else {
            Action::Process
        }
    }
}

fn route<'a>(request: &'a Request, input: &mut [u8], app: &App) -> Result<&'a [u8], Status> {
    match request.path.as_slice() {
        b"/" => Ok(b"/judge.html"),
        b"/0" => Ok(b"/register.html"),
        b"/1" => Ok(b"/log.html"),
        b"/5" => Ok(b"/picture.html"),
        b"/6" => Ok(b"/video.html"),
        b"/7" => Ok(b"/fans.html"),
        path @ (b"/2CGISQL.cgi" | b"/3CGISQL.cgi") if request.post => {
            let fields = request.credentials(input);
            input.zeroize();
            let fields = fields.ok_or(Status::BadRequest)?;
            let registering = path == b"/3CGISQL.cgi";
            let result = if registering {
                app.users.register(&fields)
            } else {
                app.users.login(&fields)
            };
            match result {
                Ok(true) if registering => Ok(b"/log.html"),
                Ok(false) if registering => Ok(b"/registerError.html"),
                Ok(true) => Ok(b"/welcome.html"),
                Ok(false) => Ok(b"/logError.html"),
                Err(e) => {
                    let op = if registering { "register" } else { "login" };
                    let (reason, status) = match e {
                        Failure::Unavailable => ("unavailable", Status::Unavailable),
                        Failure::Internal => ("error", Status::Internal),
                    };
                    app.log
                        .error(&format!("Account operation={op} result={reason}"));
                    Err(status)
                }
            }
        }
        _ if request.post => Err(Status::NotFound),
        path => Ok(path),
    }
}
