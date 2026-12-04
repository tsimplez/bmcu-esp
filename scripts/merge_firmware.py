"""按 PlatformIO 串口烧录布局生成 ESP32 首次烧录镜像"""

from pathlib import Path
import re

Import("env")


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
    add_factory_target(env)
