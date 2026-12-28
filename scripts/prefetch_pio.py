"""在 Gitee Go 并行预取 PlatformIO 工具包，失败的包交回标准构建流程下载"""

import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from platformio.platform.factory import PlatformFactory
from platformio.registry.mirror import RegistryFileMirrorIterator

from build_release import PROJECT_DIR, find_esp32_targets


def prefetch(platform, name):
    """从 PlatformIO 镜像分段下载，只有通过注册表 SHA256 校验的文件才进入下载缓存"""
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
    if dest.is_file():
        return
    print(f"下载 {file['name']} ({file['size'] / 1024 ** 2:.1f} MB)")
    temp = dest.with_suffix(".part")
    subprocess.run([
        "aria2c", "-x6", "-s6", "-c", "--file-allocation=none", "--auto-file-renaming=false",
        "--timeout=30", "--max-tries=4", "--retry-wait=3", "--summary-interval=30",
        f"--checksum=sha-256={checksum}", "-d", str(temp.parent), "-o", temp.name, url,
    ], check=True, timeout=900)
    temp.replace(dest)
    print(f"已校验 {name}")


def main():
    """按项目配置合并两个板型所需的工具包，避免重复下载"""
    packages = {}
    for target in find_esp32_targets(PROJECT_DIR):
        platform = PlatformFactory.from_env(target, autoinstall=True)
        for name, options in platform.packages.items():
            if not options.get("optional") and not platform.get_package(name):
                packages[name] = platform
    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(prefetch, packages.values(), packages))


if __name__ == "__main__":
    main()
