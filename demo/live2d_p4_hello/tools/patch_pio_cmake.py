from pathlib import Path

Import("env")  # noqa: F821

from platformio.project.config import ProjectConfig


platform = env.PioPlatform()
get_package_dir = platform.get_package_dir
core_dir = Path(ProjectConfig.get_instance().get("platformio", "core_dir"))
cmake_dir = core_dir / "tools" / "tool-cmake"


def get_package_dir_with_cmake_fallback(name):
    package_dir = get_package_dir(name)
    if name == "tool-cmake" and (
        not package_dir or not (Path(package_dir) / "bin" / "cmake").is_file()
    ):
        if (cmake_dir / "bin" / "cmake").is_file():
            return str(cmake_dir)
    return package_dir


platform.get_package_dir = get_package_dir_with_cmake_fallback
