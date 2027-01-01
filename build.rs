use std::env;
use std::os::unix::fs::symlink;
use std::path::PathBuf;

fn main() {
    // Cargo 的 OUT_DIR 为 <profile>/build/<package>/out。
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    let profile = out.ancestors().nth(3).unwrap().canonicalize().unwrap();
    let package = env::current_dir().unwrap();
    let dest = profile.join("root");
    let source = package.join("root");
    println!("cargo:rerun-if-changed=build.rs");

    if !dest.is_symlink() && !dest.try_exists().unwrap() {
        // 仓库内的构建目录随源码一起移动时，保持链接有效。
        let target = match profile.strip_prefix(&package) {
            Ok(relative) => {
                let mut path = PathBuf::new();
                for _ in relative.components() {
                    path.push("..");
                }
                path.join("root")
            }
            Err(_) => source.clone(),
        };
        symlink(target, &dest).expect("无法创建静态资源目录链接");
    }
    if dest.is_symlink() {
        if dest.canonicalize().is_ok_and(|root| root == source) {
            // 删除开发链接后，即使源码未变也能通过下一次构建恢复。
            println!("cargo:rerun-if-changed={}", dest.display());
        } else {
            println!("cargo:warning=已有 root 链接未指向当前源码页面，已保留。请核对站点或使用 -r 指定目录");
        }
    }
}
