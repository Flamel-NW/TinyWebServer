use std::process::ExitCode;
use tiny_web_server::db::{migrate, Source};

const USAGE: &str = "用法  migrate_users --source form|raw
  form  解码旧网页写入的表单值
  raw   原样读取旧表的二进制字段";

fn main() -> ExitCode {
    let args = std::env::args_os().skip(1).collect::<Vec<_>>();
    let source = match args.as_slice() {
        [flag] if flag == "--help" => {
            println!("{USAGE}");
            return ExitCode::SUCCESS;
        }
        [flag, mode] if flag == "--source" && mode == "form" => Source::Form,
        [flag, mode] if flag == "--source" && mode == "raw" => Source::Raw,
        _ => {
            eprintln!("{USAGE}");
            return ExitCode::FAILURE;
        }
    };
    match migrate(source) {
        Ok(()) => {
            println!("迁移完成，请核对行数和登录结果。");
            ExitCode::SUCCESS
        }
        Err(err) => {
            eprintln!("{err}");
            ExitCode::FAILURE
        }
    }
}
