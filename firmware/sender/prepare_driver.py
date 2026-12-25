"""Copy ESP-IDF's esp_wifi component into the build folder and make two of
its library symbols overridable (see README.md, "Driver patch").
Run by CMakeLists.txt at configure time: prepare_driver.py IDF_PATH OUTPUT."""
from pathlib import Path
import runpy
import shutil
import sys

idf = Path(sys.argv[1])
output = Path(sys.argv[2])
source = idf / "components/esp_wifi"
output.mkdir(parents=True, exist_ok=True)
for item in source.iterdir():
    if item.name == "lib":
        continue
    target = output / item.name
    if item.is_dir():
        shutil.copytree(item, target, dirs_exist_ok=True)
    else:
        shutil.copyfile(item, target)
library = output / "lib/esp32s3/libnet80211.a"
shutil.copytree(source / "lib/esp32s3", library.parent, dirs_exist_ok=True)
cmake = output / "CMakeLists.txt"
cmake.write_text(cmake.read_text().replace(
    "../wpa_supplicant/", f"{idf.as_posix()}/components/wpa_supplicant/"))
sys.argv = [str(Path(__file__).with_name("weaken_validator.py")),
            str(source / "lib/esp32s3/libnet80211.a"), str(library)]
runpy.run_path(sys.argv[0], run_name="__main__")
library = output / "lib/esp32s3/libpp.a"
sys.argv = [str(Path(__file__).with_name("weaken_validator.py")),
            str(source / "lib/esp32s3/libpp.a"), str(library),
            "mac_tx_set_duration", "dlp_tx_set_duration"]
runpy.run_path(sys.argv[0], run_name="__main__")
