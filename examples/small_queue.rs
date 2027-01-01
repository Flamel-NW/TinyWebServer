//! 仅留一个排队位置，供联调复现工作队列满时的处理。
use tiny_web_server::{config::Config, server};

fn main() -> Result<(), Box<dyn std::error::Error>> {
    if let Some(config) = Config::parse(std::env::args_os().skip(1))? {
        server::run(config, 1)?;
    }
    Ok(())
}
