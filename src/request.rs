use zeroize::Zeroizing;

const MAX_HEADERS: usize = 16 * 1024;
const MAX_BODY: usize = 64 * 1024;
pub const INPUT_LIMIT: usize = MAX_HEADERS + MAX_BODY;

#[derive(Debug, PartialEq, Eq)]
pub enum Parse {
    Incomplete,
    Continue,
    Ready,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Error {
    BadRequest,
    BodyTooLarge,
    HeadersTooLarge,
    ExpectationFailed,
}

use Error::*;

pub struct Credentials {
    pub name: Vec<u8>,
    pub password: Zeroizing<Vec<u8>>,
}

fn decode(input: &[u8], form: bool, limit: usize) -> Option<Zeroizing<Vec<u8>>> {
    let mut out = Zeroizing::new(Vec::with_capacity(input.len().min(limit)));
    let mut bytes = input.iter().copied();
    while let Some(b) = bytes.next() {
        let b = match b {
            b'+' if form => b' ',
            b'%' => {
                let hi = char::from(bytes.next()?).to_digit(16)?;
                let lo = char::from(bytes.next()?).to_digit(16)?;
                (hi * 16 + lo) as u8
            }
            _ => b,
        };
        if b.is_ascii_control() || out.len() == limit {
            return None;
        }
        out.push(b);
    }
    Some(out)
}

pub fn credential(input: &[u8], encoded: bool) -> Option<Zeroizing<Vec<u8>>> {
    if input.is_empty() {
        return None;
    }
    if encoded {
        return decode(input, true, 100);
    }
    (input.len() <= 100 && !input.iter().any(u8::is_ascii_control))
        .then(|| Zeroizing::new(input.to_vec()))
}

#[derive(Default)]
pub struct Request {
    start: usize,
    scan: usize,
    headers_done: bool,
    length: Option<usize>,
    expect: bool,
    host: bool,
    close: bool,
    non_form: bool,
    pub post: bool,
    pub path: Vec<u8>,
}

fn split(data: &[u8], sep: u8) -> Option<(&[u8], &[u8])> {
    let i = data.iter().position(|b| *b == sep)?;
    Some((&data[..i], &data[i + 1..]))
}

impl Request {
    pub fn size(&self) -> usize {
        self.start + self.length.unwrap_or(0)
    }
    pub fn keep_alive(&self) -> bool {
        !self.close
    }

    /// input 从请求首字节开始，只追加新数据。空行之后不再扫描正文。
    pub fn parse(&mut self, input: &[u8]) -> Result<Parse, Error> {
        while !self.headers_done {
            while self.scan < input.len() && !matches!(input[self.scan], b'\n' | b'\r') {
                self.scan += 1;
            }
            if input.get(self.scan) == Some(&b'\n') {
                return Err(BadRequest);
            }
            if self.scan + 1 >= input.len() {
                return if input.len() >= MAX_HEADERS {
                    Err(HeadersTooLarge)
                } else {
                    Ok(Parse::Incomplete)
                };
            }
            if self.scan + 2 > MAX_HEADERS {
                return Err(HeadersTooLarge);
            }
            let line = &input[self.start..self.scan];
            if input[self.scan + 1] != b'\n'
                || line.iter().any(|b| b.is_ascii_control() && *b != b'\t')
            {
                return Err(BadRequest);
            }
            if self.start == 0 {
                self.request_line(line).ok_or(BadRequest)?;
            } else if line.is_empty() {
                if !self.host {
                    return Err(BadRequest);
                }
                self.headers_done = true;
            } else {
                self.header(line)?;
            }
            self.scan += 2;
            self.start = self.scan;
            if self.headers_done
                && self.expect
                && self.size() > self.start
                && input.len() == self.start
            {
                return Ok(Parse::Continue);
            }
        }
        Ok(if input.len() >= self.size() {
            Parse::Ready
        } else {
            Parse::Incomplete
        })
    }

    fn request_line(&mut self, line: &[u8]) -> Option<()> {
        let (method, rest) = split(line, b' ')?;
        self.post = match method {
            b"POST" => true,
            b"GET" => false,
            _ => return None,
        };
        let (target, version) = split(rest, b' ')?;
        if version != b"HTTP/1.1" || target.contains(&b'#') || target.contains(&b'\t') {
            return None;
        }
        let mut path = target.split(|b| *b == b'?').next()?;
        for prefix in [b"http://".as_slice(), b"https://"] {
            if path
                .get(..prefix.len())
                .is_some_and(|s| s.eq_ignore_ascii_case(prefix))
            {
                let rest = &path[prefix.len()..];
                if rest.is_empty() || rest.starts_with(b"/") {
                    return None;
                }
                path = rest
                    .iter()
                    .position(|b| *b == b'/')
                    .map_or(b"/".as_slice(), |i| &rest[i..]);
                break;
            }
        }
        if !path.starts_with(b"/") {
            return None;
        }
        self.path = std::mem::take(&mut *decode(path, false, MAX_HEADERS)?);
        Some(())
    }

    fn header(&mut self, line: &[u8]) -> Result<(), Error> {
        let (name, value) = split(line, b':').ok_or(BadRequest)?;
        if name.is_empty() || name.iter().any(u8::is_ascii_whitespace) {
            return Err(BadRequest);
        }
        let value = value.trim_ascii();
        let mut tokens = value.split(|b| *b == b',').map(<[u8]>::trim_ascii);
        if name.eq_ignore_ascii_case(b"host") {
            if self.host || value.is_empty() {
                return Err(BadRequest);
            }
            self.host = true;
        } else if name.eq_ignore_ascii_case(b"content-length") {
            if self.length.is_some() || !value.iter().all(u8::is_ascii_digit) {
                return Err(BadRequest);
            }
            let length = std::str::from_utf8(value)
                .map_err(|_| BadRequest)?
                .parse::<usize>()
                .map_err(|_| BadRequest)?;
            if length > MAX_BODY {
                return Err(BodyTooLarge);
            }
            self.length = Some(length);
        } else if name.eq_ignore_ascii_case(b"transfer-encoding") {
            return Err(BadRequest);
        } else if name.eq_ignore_ascii_case(b"expect") {
            if !tokens.all(|v| v.eq_ignore_ascii_case(b"100-continue")) {
                return Err(ExpectationFailed);
            }
            self.expect = true;
        } else if name.eq_ignore_ascii_case(b"connection") {
            self.close |= tokens.any(|v| v.eq_ignore_ascii_case(b"close"));
        } else if name.eq_ignore_ascii_case(b"content-type") {
            self.non_form = !value
                .split(|b| *b == b';')
                .next()
                .unwrap()
                .trim_ascii()
                .eq_ignore_ascii_case(b"application/x-www-form-urlencoded");
        }
        Ok(())
    }

    pub fn credentials(&self, input: &[u8]) -> Option<Credentials> {
        if !self.headers_done || self.non_form {
            return None;
        }
        let body = input.get(self.start..self.size())?;
        let body = body.strip_suffix(b"&").unwrap_or(body);
        let (mut name, mut password) = (None, None);
        for field in body.split(|b| *b == b'&') {
            let (key, value) = split(field, b'=')?;
            match decode(key, true, MAX_BODY)?.as_slice() {
                b"user" if name.is_none() => name = Some(credential(value, true)?.to_vec()),
                b"password" if password.is_none() => password = Some(credential(value, true)?),
                b"user" | b"password" => return None,
                _ => {
                    decode(value, true, MAX_BODY)?;
                }
            }
        }
        Some(Credentials {
            name: name?,
            password: password?,
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn fragmented_pipeline() {
        let body = "password=%2B%26%3D&us%65r=%E6%B5%8B+name&";
        let req = format!(
            "POST /2CGISQL.cgi?src=x HTTP/1.1\r\nHost: h\r\nContent-Length: {}\r\n\r\n{body}",
            body.len()
        );
        let pipeline = format!("{req}GET / HTTP/1.1\r\nHost: h\r\n\r\n");
        let mut parser = Request::default();
        for n in 0..req.len() {
            assert_eq!(parser.parse(&req.as_bytes()[..n]), Ok(Parse::Incomplete));
        }
        assert_eq!(parser.parse(pipeline.as_bytes()), Ok(Parse::Ready));
        assert_eq!(parser.size(), req.len());
        assert_eq!(parser.path, b"/2CGISQL.cgi");
        assert!(parser.post && parser.keep_alive());
        let fields = parser.credentials(pipeline.as_bytes()).unwrap();
        assert_eq!(fields.name, "测 name".as_bytes());
        assert_eq!(fields.password.as_slice(), b"+&=");
    }

    #[test]
    fn continue_once() {
        let head =
            b"POST /5 HTTP/1.1\r\nHost: x\r\nExpect: 100-Continue\r\nContent-Length: 2\r\n\r\n";
        let mut req = Request::default();
        assert_eq!(req.parse(head), Ok(Parse::Continue));
        assert_eq!(req.parse(head), Ok(Parse::Incomplete));
        assert_eq!(req.parse(&[&head[..], b"ab"].concat()), Ok(Parse::Ready));
        assert_eq!(
            Request::default().parse(&[&head[..], b"a"].concat()),
            Ok(Parse::Incomplete)
        );
    }

    #[test]
    fn malformed_and_limits() {
        for (line, err) in [
            ("Content-Length: +1", BadRequest),
            ("Content-Length: 1\r\nContent-Length: 1", BadRequest),
            ("Transfer-Encoding: chunked", BadRequest),
            ("Host: x", BadRequest),
            ("Expect: other", ExpectationFailed),
            ("Content-Length: 65537", BodyTooLarge),
        ] {
            let data = format!("GET / HTTP/1.1\r\nHost: h\r\n{line}\r\n\r\n");
            assert_eq!(Request::default().parse(data.as_bytes()), Err(err));
        }
        assert_eq!(
            Request::default().parse(&vec![b'a'; MAX_HEADERS]),
            Err(HeadersTooLarge)
        );
        for bad in [
            "GET / HTTP/1.1\n",
            "GET / HTTP/1.1\r\n\r\n",
            "GET /%00 HTTP/1.1\r\n",
        ] {
            assert_eq!(Request::default().parse(bad.as_bytes()), Err(BadRequest));
        }
    }

    #[test]
    fn forms_and_paths() {
        let mut request = Request::default();
        let data = b"GET https://h/a+b%2Fc?q HTTP/1.1\r\nHost: h\r\nConnection: x, CLOSE\r\n\r\n";
        assert_eq!(request.parse(data), Ok(Parse::Ready));
        assert_eq!(request.path, b"/a+b/c");
        assert!(!request.keep_alive());
        for body in [
            "user=a&password=",
            "user=a&password=%",
            "user=a&user=b&password=x",
            "user=a&password=x%0a",
            &format!("user=a&password={}", "x".repeat(101)),
        ] {
            let data = format!(
                "POST / HTTP/1.1\r\nHost: h\r\nContent-Length: {}\r\n\r\n{body}",
                body.len()
            );
            let mut req = Request::default();
            assert_eq!(req.parse(data.as_bytes()), Ok(Parse::Ready));
            assert!(req.credentials(data.as_bytes()).is_none());
        }
    }
}
