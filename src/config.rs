use std::ffi::{OsStr, OsString};
use std::os::unix::ffi::OsStrExt;
use std::path::PathBuf;

pub const USAGE: &str = "用法  main [选项]
  -p 端口      1–65535，默认 81
  -c 连接数    MySQL 连接池容量 1–1024，默认 8
  -t 线程数    工作线程数 1–1024，默认 8
  -a 模型      0 Proactor（默认），1 Reactor
  -m 触发模式  监听和连接依次为 0 LT/LT（默认），1 LT/ET，2 ET/LT，3 ET/ET
  -o 延迟关闭  0 直接关闭（默认），1 最多等待对端 1 秒
  -w 日志模式  0 同步（默认），1 异步
  -l 关闭日志  0 保留日志（默认），1 关闭日志
  -r, --root  静态资源目录，默认使用可执行文件旁的 root/
  -h, --help  显示帮助并退出
启动前设置 TWS_DB_USER 以及 TWS_DB_PASSWORD_FILE 或 TWS_DB_PASSWORD。";

#[derive(Debug)]
pub struct Config {
    pub port: u16,
    pub connections: usize,
    pub threads: usize,
    pub reactor: bool,
    pub listener_et: bool,
    pub client_et: bool,
    pub linger: bool,
    pub async_log: bool,
    pub no_log: bool,
    pub root: PathBuf,
}

impl Config {
    pub fn parse<T: Into<OsString>>(
        args: impl IntoIterator<Item = T>,
    ) -> Result<Option<Self>, String> {
        let mut config = Self {
            port: 81,
            connections: 8,
            threads: 8,
            reactor: false,
            listener_et: false,
            client_et: false,
            linger: false,
            async_log: false,
            no_log: false,
            root: PathBuf::new(),
        };
        let mut help = false;
        let mut args = args.into_iter().map(Into::<OsString>::into);
        while let Some(arg) = args.next() {
            let arg = arg.as_bytes();
            if arg == b"--" {
                if args.next().is_some() {
                    return Err("不接受位置参数，请使用 --help 查看用法".into());
                }
                break;
            }
            if matches!(arg, b"--help" | b"-h") {
                help = true;
                continue;
            }
            // 选项名和数值是 ASCII，路径可以包含任意 Linux 文件名字节。
            let (flag, attached) = if arg == b"--root" {
                ("-r", None)
            } else if let Some(value) = arg.strip_prefix(b"--root=") {
                ("-r", Some(value))
            } else if let Some(
                flag @ ("-p" | "-c" | "-t" | "-a" | "-m" | "-o" | "-w" | "-l" | "-r"),
            ) = arg.get(..2).and_then(|s| std::str::from_utf8(s).ok())
            {
                (flag, arg.get(2..).filter(|v| !v.is_empty()))
            } else {
                return Err("未知选项或位置参数，请使用 --help 查看用法".into());
            };
            let value = attached
                .map(|bytes| OsStr::from_bytes(bytes).to_owned())
                .or_else(|| args.next())
                .filter(|v| !v.is_empty())
                .ok_or_else(|| format!("{flag} 缺少参数"))?;
            let number = |min: u16, max: u16| {
                value
                    .to_str()
                    .and_then(|s| s.parse::<u16>().ok())
                    .filter(|n| {
                        (min..=max).contains(n)
                            && value.as_bytes().iter().all(u8::is_ascii_digit)
                            && (max >= 10 || value.len() == 1)
                    })
                    .ok_or_else(|| format!("{flag} 需要范围内的整数 {min}–{max}"))
            };
            match flag {
                "-p" => config.port = number(1, 65535)?,
                "-c" => config.connections = number(1, 1024)?.into(),
                "-t" => config.threads = number(1, 1024)?.into(),
                "-a" => config.reactor = number(0, 1)? == 1,
                "-m" => {
                    let mode = number(0, 3)?;
                    config.listener_et = mode & 2 != 0;
                    config.client_et = mode & 1 != 0;
                }
                "-o" => config.linger = number(0, 1)? == 1,
                "-w" => config.async_log = number(0, 1)? == 1,
                "-l" => config.no_log = number(0, 1)? == 1,
                "-r" => config.root = value.into(),
                _ => unreachable!(),
            }
        }
        if help {
            return Ok(None);
        }
        if config.root.as_os_str().is_empty() {
            config.root = std::env::current_exe()
                .map_err(|e| e.to_string())?
                .with_file_name("root");
        }
        Ok(Some(config))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn parse(args: &str) -> Result<Option<Config>, String> {
        Config::parse(args.split_whitespace().map(str::to_owned))
    }

    #[test]
    fn root_preserves_path_bytes() {
        let path = OsStr::from_bytes(b"my pages/\xff");
        for flag in ["-r", "--root"] {
            let config = Config::parse([OsStr::new(flag), path]).unwrap().unwrap();
            assert_eq!(config.root.as_os_str(), path);
        }
        for prefix in ["-r", "--root="] {
            let mut arg = OsString::from(prefix);
            arg.push(path);
            let config = Config::parse([arg]).unwrap().unwrap();
            assert_eq!(config.root.as_os_str(), path);
        }
        for option in ["-r", "--root"] {
            assert!(Config::parse([option, ""]).is_err());
        }
    }

    #[test]
    fn end_of_options_and_invalid_bytes() {
        assert_eq!(parse("-p 9006 --").unwrap().unwrap().port, 9006);
        assert!(parse("--help --").unwrap().is_none());
        assert!(parse("-- -p 9006").is_err());
        assert!(parse("-h -- path").is_err());
        let invalid = OsStr::from_bytes(b"\xff");
        assert!(Config::parse([invalid]).is_err());
        assert!(Config::parse([OsStr::new("-p"), invalid]).is_err());
        assert!(Config::parse([OsStr::from_bytes(b"-m\xff")]).is_err());
    }

    #[test]
    fn options() {
        let c = parse("").unwrap().unwrap();
        assert_eq!((c.port, c.threads, c.connections), (81, 8, 8));
        assert!(c.root.ends_with("root"));
        let c = parse("-p65535 -t 1024 -c1 -m 3 -a1 -o1 -w1 -l1 --root=web")
            .unwrap()
            .unwrap();
        assert_eq!((c.port, c.threads, c.connections), (65535, 1024, 1));
        assert!(c.reactor && c.listener_et && c.client_et && c.linger && c.no_log && c.async_log);
        assert_eq!(c.root, PathBuf::from("web"));
        assert!(parse("--help").unwrap().is_none());
        for args in [
            "-p 0", "-p +1", "-p65536", "-t", "-t 1025", "-c0", "-m 4", "-w 01", "-a -1", "-o 2",
            "-l 1x", "-r", "--root=", "--other", "stray",
        ] {
            assert!(parse(args).is_err(), "{args}");
        }
    }
}
