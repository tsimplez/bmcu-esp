"""在 Gitee Go 并行预取 ESP32 工具包，避免首次构建下载超时"""

import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from aria2c import ARIA2C
from platformio.platform.factory import PlatformFactory
from platformio.registry.mirror import RegistryFileMirrorIterator

from build_release import PROJECT_DIR, find_esp32_targets


def prefetch(platform, name):
    """按 PlatformIO 的镜像和缓存规则下载，通过注册表 SHA256 校验后再入缓存"""
    manager = platform.pm
    spec = platform.get_package_spec(name)
    package = manager.fetch_registry_package(spec)
    version = manager.pick_best_registry_version(package["versions"], spec)
    file = manager.pick_compatible_pkg_file(version["files"])
    checksum = file["checksum"]["sha256"]
    url, mirror_checksum = next(RegistryFileMirrorIterator(file["download_url"]))
    if mirror_checksum and mirror_checksum != checksum:
        raise ValueError(f"{name} 镜像校验值与注册表不一致")
    dest = Path(manager.compute_download_path(url, checksum))
    if dest.exists():
        return
    print(f"下载 {name} ({file['size'] / 1024 ** 2:.1f} MB)")
    temp = dest.with_suffix(".part")
    subprocess.run([
        ARIA2C, "-x8", "-s8", "--file-allocation=none", "--auto-file-renaming=false",
        "--timeout=30", "--max-tries=3", "--retry-wait=3", "--summary-interval=30",
        f"--checksum=sha-256={checksum}", "-d", str(temp.parent), "-o", temp.name, url,
    ], check=True, timeout=900)
    temp.replace(dest)


if __name__ == "__main__":
    packages = {}
    for target in find_esp32_targets(PROJECT_DIR):
        platform = PlatformFactory.from_env(target, autoinstall=True)
        for name, options in platform.packages.items():
            if not options.get("optional") and not platform.get_package(name):
                packages[name] = platform
    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(prefetch, packages.values(), packages))
