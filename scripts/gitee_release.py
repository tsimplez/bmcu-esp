"""为 Gitee Go 暂存固件，并通过公开接口检查发行版附件"""

import argparse
import json
import shutil
import time
from pathlib import Path
from urllib.request import urlopen

from build_release import PROJECT_DIR, resolve_version

RELEASES = "https://gitee.com/api/v5/repos/tsimplez/bmcu-esp/releases"
TARGETS = ("esp32c3_air", "esp32s3")
SUFFIXES = (".bin", ".factory.bin")


def stage(version: str) -> None:
    """在工作区根目录生成插件所需的固定文件名，同步清单但保留 dist 原件"""
    dist = PROJECT_DIR / "dist"
    manifest = json.loads((dist / "manifest.json").read_text(encoding="utf-8"))
    if set(manifest) != set(TARGETS):
        raise ValueError("板型变化，请同步更新 Gitee 流水线的附件列表")
    for target, entry in manifest.items():
        if entry["version"] != version or entry["url"] != f"{target}-{version}.bin":
            raise ValueError(f"{target} 清单与标签不符")
        for suffix in SUFFIXES:
            source = dist / f"{target}-{version}{suffix}"
            if not source.stat().st_size:
                raise ValueError(f"固件为空 {source.name}")
            shutil.copyfile(source, target + suffix)
        entry["url"] = target + ".bin"
    Path("manifest.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def verify(tag: str) -> None:
    """回读公开发行版的附件列表，避免只生成源码包也被判定为成功"""
    with urlopen(f"{RELEASES}/tags/{tag}", timeout=20) as response:
        release = json.load(response)
    if not release or release["tag_name"] != tag:
        raise RuntimeError(f"找不到发行版 {tag}")
    with urlopen(f"{RELEASES}/{release['id']}/attach_files", timeout=20) as response:
        files = json.load(response)
    expected = {target + suffix for target in TARGETS for suffix in SUFFIXES} | {"manifest.json"}
    missing = expected - {item["name"] for item in files if item["size"] > 0 and item["browser_download_url"]}
    if missing:
        raise RuntimeError("发行版缺少有效附件 " + ", ".join(sorted(missing)))
    print(f"{tag} 已发布 {len(expected)} 个附件")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("stage", "verify"))
    parser.add_argument("tag")
    args = parser.parse_args()
    version = resolve_version(PROJECT_DIR, args.tag)
    if args.action == "stage":
        stage(version)
    else:
        for attempt in range(3):
            try:
                verify(args.tag)
                break
            except (OSError, RuntimeError):
                if attempt == 2:
                    raise
                time.sleep(5)
