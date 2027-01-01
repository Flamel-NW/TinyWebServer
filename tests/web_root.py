"""在最小 Cargo 项目中验证开发站点链接，避免改动现有构建目录。"""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def build(package, target):
    env = dict(os.environ, CARGO_TARGET_DIR=str(target))
    env.pop("CARGO_BUILD_TARGET", None)
    return subprocess.run(
        ["cargo", "build", "--offline"], cwd=package, env=env,
        capture_output=True, text=True, check=True, timeout=60,
    ).stderr


def main():
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        package = work / "site"
        (package / "src").mkdir(parents=True)
        (package / "root").mkdir()
        (package / "root/judge.html").write_text("home")
        shutil.copyfile(Path(__file__).resolve().parents[1] / "build.rs", package / "build.rs")
        (package / "Cargo.toml").write_text('[package]\nname = "site"\nversion = "0.1.0"\nedition = "2021"\n')
        (package / "src/main.rs").write_text("fn main() {}")

        target = package / "target"
        build(package, target)
        dest = target / "debug/root"
        assert dest.is_symlink() and dest.resolve() == package / "root"
        dest.unlink()
        build(package, target)
        assert dest.resolve() == package / "root"

        package = package.rename(work / "moved")
        assert (package / "target/debug/root").resolve() == package / "root"
        target = work / "external"
        build(package, target)
        dest = target / "debug/root"
        assert dest.resolve() == package / "root"

        custom = work / "custom"
        custom.mkdir()
        dest.unlink()
        dest.symlink_to(custom)
        assert "已有 root 链接" in build(package, target)
        assert dest.resolve() == custom
        dest.unlink()
        dest.mkdir()
        (dest / "user").write_text("preserve")
        build(package, target)
        assert (dest / "user").read_text() == "preserve"
    print("开发链接恢复、整体移动、独立构建目录和已有站点保留通过")


if __name__ == "__main__":
    main()
