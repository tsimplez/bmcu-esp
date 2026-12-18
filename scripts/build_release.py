"""编译所有 ESP32 构建环境并生成发布产物"""

import argparse
import datetime
import hashlib
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple

PROJECT_DIR = Path(__file__).resolve().parents[1]
VERSION_HEADER = Path("src") / "version.h"
VERSION_PATTERN = re.compile(r"[0-9]{2}\.[0-9]{2}\.[0-9]{2}(?:\.[0-9]{1,3})?")


def read_firmware_version(project_dir: Path) -> str:
    """从 src/version.h 读取 FW_VERSION"""
    header = (project_dir / VERSION_HEADER).read_text(encoding="utf-8")
    match = re.search(r'^\s*#define\s+FW_VERSION\s+"([^"]+)"', header, re.MULTILINE)
    if not match:
        raise RuntimeError("无法从 src/version.h 读取 FW_VERSION")
    return match.group(1)


def validate_version(version: str) -> None:
    """校验固件版本格式和日期"""
    if not VERSION_PATTERN.fullmatch(version):
        raise ValueError("版本格式必须为 YY.MM.DD 或 YY.MM.DD.修订号")
    try:
        datetime.date(2000 + int(version[:2]), int(version[3:5]), int(version[6:8]))
    except ValueError as exc:
        raise ValueError(f"版本日期无效：{version}") from exc


def resolve_version(project_dir: Path, tag: Optional[str]) -> str:
    """按标签校验并返回与源码一致的固件版本"""
    version = read_firmware_version(project_dir)
    validate_version(version)
    if tag is None:
        return version
    if not tag.startswith("v"):
        raise ValueError("发布标签必须以 v 开头")
    tag_version = tag[1:]
    validate_version(tag_version)
    if tag_version != version:
        raise ValueError(f"标签版本 {tag_version} 必须与 src/version.h 的 FW_VERSION {version} 一致")
    return version


def git_output(project_dir: Path, *args: str) -> str:
    """执行 git 并返回去掉首尾空白后的标准输出"""
    result = subprocess.run(
        ["git", *args],
        cwd=project_dir,
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    return result.stdout.strip()


def commit_notes(project_dir: Path) -> str:
    """读取当前提交标题作为清单备注"""
    try:
        return git_output(project_dir, "log", "-1", "--pretty=%s")
    except (OSError, subprocess.CalledProcessError):
        return ""


def find_esp32_targets(project_dir: Path) -> List[str]:
    """从 PlatformIO 配置中找出所有 ESP32 构建环境"""
    pio = [sys.executable, "-m", "platformio"]
    output = subprocess.check_output(
        [*pio, "project", "config", "--json-output"],
        cwd=project_dir,
        text=True,
        encoding="utf-8",
    )
    config = json.loads(output)
    targets: List[str] = []
    for section, options in config:
        if not section.startswith("env:"):
            continue
        platform = str(dict(options).get("platform", "")).split("@", 1)[0].strip()
        if platform == "espressif32":
            targets.append(section[len("env:"):])
    if not targets:
        raise RuntimeError("未找到可发布的 ESP32 构建环境")
    return targets


def build_targets(project_dir: Path, targets: List[str]) -> None:
    """调用 PlatformIO 编译指定的 ESP32 构建环境"""
    pio = [sys.executable, "-m", "platformio"]
    command = [*pio, "run", *(arg for target in targets for arg in ("-e", target))]
    print("编译环境：" + "、".join(targets))
    subprocess.run(command, cwd=project_dir, check=True)


def reset_dist(project_dir: Path) -> Path:
    """清空发布目录并返回其绝对路径"""
    project_root = project_dir.resolve()
    dist = (project_root / "dist").resolve()
    if dist.parent != project_root or dist.name != "dist":
        raise RuntimeError("发布目录不在项目目录内")
    if dist.exists():
        shutil.rmtree(dist)
    dist.mkdir(parents=True)
    return dist


def package_firmware(
    project_dir: Path,
    targets: List[str],
    version: str,
    notes: str,
) -> List[Path]:
    """收集应用固件和首次烧录完整镜像，并生成 OTA 清单"""
    dist = reset_dist(project_dir)
    manifest: Dict[str, Dict[str, object]] = {}
    for target in targets:
        build_dir = project_dir / ".pio" / "build" / target
        firmware = build_dir / "firmware.bin"
        if not firmware.is_file():
            raise RuntimeError(f"缺少应用固件：{firmware}")
        data = firmware.read_bytes()
        if version.encode("ascii") not in data:
            raise RuntimeError(f"{target} 固件不包含版本号 {version}，请重新编译")
        ota_name = f"{target}-{version}.bin"
        (dist / ota_name).write_bytes(data)
        manifest[target] = {
            "version": version,
            "notes": notes,
            "url": ota_name,
            "size": len(data),
            "md5": hashlib.md5(data).hexdigest(),
        }
        factory_name = f"{target}-{version}.factory.bin"
        factory = build_dir / factory_name
        if not factory.is_file():
            raise RuntimeError(f"缺少首次烧录完整镜像：{factory}")
        (dist / factory.name).write_bytes(factory.read_bytes())
    (dist / "manifest.json").write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )
    return sorted(path for path in dist.iterdir() if path.is_file())


def build_release(
    project_dir: Path = PROJECT_DIR,
    tag: Optional[str] = None,
    skip_build: bool = False,
) -> Tuple[str, List[Path]]:
    """校验版本，按需编译并打包所有 ESP32 发布产物"""
    version = resolve_version(project_dir, tag)
    targets = find_esp32_targets(project_dir)
    if not skip_build:
        build_targets(project_dir, targets)
    files = package_firmware(project_dir, targets, version, commit_notes(project_dir))
    return version, files


def main(argv: Optional[List[str]] = None) -> int:
    """命令行入口：编译并打包 ESP32 固件"""
    parser = argparse.ArgumentParser(description="编译并打包所有 ESP32 固件")
    parser.add_argument("--tag", help="发布标签，例如 v26.12.18；提供时校验与 FW_VERSION 一致")
    parser.add_argument("--skip-build", action="store_true", help="跳过编译，直接打包现有构建产物")
    args = parser.parse_args(argv)
    try:
        version, files = build_release(PROJECT_DIR, args.tag, args.skip_build)
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 1
    print(f"已生成版本 {version} 的发布产物（{len(files)} 个文件）：")
    for path in files:
        print(f"  {path.relative_to(PROJECT_DIR)} ({path.stat().st_size} 字节)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
