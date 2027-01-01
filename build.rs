use std::env;
use std::os::unix::fs::symlink;
use std::path::PathBuf;

fn main() {
    // Cargo 的 OUT_DIR 为 <profile>/build/<package>/out。
    // 开发构建直接使用源码页面，避免复制媒体文件或覆盖已有站点。
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    let dest = out.ancestors().nth(3).unwrap().join("root");
    let source = PathBuf::from(env::var_os("CARGO_MANIFEST_DIR").unwrap()).join("root");
    println!("cargo:rerun-if-changed=build.rs");
    if !dest.is_symlink() && !dest.exists() {
        symlink(source, dest).expect("无法创建静态资源目录链接");
    }
}
