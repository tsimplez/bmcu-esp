"""按 PlatformIO 串口烧录布局生成 ESP32 首次烧录镜像"""

from pathlib import Path
import re

Import("env")


def relocate_initial_ota_image(env):
    """把串口烧录及合并镜像的 boot_app0 移到板型指定的 otadata 分区"""
    offset = env.GetProjectOption("custom_ota_data_offset", "")
    if not offset:
        return
    images = list(env["FLASH_EXTRA_IMAGES"])
    slots = [i for i, (_, path) in enumerate(images) if Path(env.subst(str(path))).name == "boot_app0.bin"]
    if len(slots) != 1:
        raise RuntimeError("无法定位 PlatformIO 的 boot_app0 初始 OTA 镜像")
    i = slots[0]
    previous, path = images[i]
    images[i] = (offset, path)
    env.Replace(FLASH_EXTRA_IMAGES=images)

    if previous != offset:
        # PlatformIO 的 esptool 上传参数在 post 脚本执行前已经展开
        flags = list(env["UPLOADERFLAGS"])
        path = env.subst(str(path))
        matches = [j for j in range(1, len(flags)) if flags[j - 1] == previous and flags[j] == path]
        if len(matches) != 1:
            raise RuntimeError("无法重定位 PlatformIO 串口上传的 boot_app0 地址")
        flags[matches[0] - 1] = offset
        env.Replace(UPLOADERFLAGS=flags)


def add_factory_target(env):
    """将从 0x0 烧录的完整镜像注册为默认固件构建产物"""
    build_dir = Path(env.subst("$BUILD_DIR"))
    project_dir = Path(env.subst("$PROJECT_DIR"))
    version_header = (project_dir / "src" / "version.h").read_text(encoding="utf-8")
    match = re.search(r'^\s*#define\s+FW_VERSION\s+"([^"]+)"', version_header, re.MULTILINE)
    if not match:
        raise RuntimeError("无法从 src/version.h 读取 FW_VERSION")

    # 复用串口上传的 bootloader、分区表、OTA 初始数据和应用地址
    images = [*env["FLASH_EXTRA_IMAGES"], ("$ESP32_APP_OFFSET", "$BUILD_DIR/${PROGNAME}.bin")]
    flash_args = [f'{offset} "${{SOURCES[{i}]}}"' for i, (offset, _) in enumerate(images)]
    factory = env.Command(
        str(build_dir / f"{env.subst('$PIOENV')}-{match[1]}.factory.bin"),
        [env.subst(str(path)) for _, path in images],
        env.VerboseAction(
            " ".join(['"$OBJCOPY"', "--chip", env.BoardConfig().get("build.mcu"),
                      "merge-bin", "--target-offset", "0x0", "-o", '"$TARGET"', *flash_args]),
            "Merging $TARGET",
        ),
    )
    env.Depends("buildprog", factory)


if env.PioPlatform().name == "espressif32":
    relocate_initial_ota_image(env)
    add_factory_target(env)
