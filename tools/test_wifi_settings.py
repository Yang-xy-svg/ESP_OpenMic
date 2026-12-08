"""Host regression: run the real RevK store parser and OpenMic BLE WiFi handler.

Requires GCC (the store parser uses GNU nested functions). Only ESP/NVS/radio
services are stubbed. Generated sources and executable stay in build/wifi-test.
Run: python tools/test_wifi_settings.py
"""
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[1]
out = root / "build" / "wifi-test"
out.mkdir(parents=True, exist_ok=True)
revk = root / "components" / "ESP32-RevK"
settings = (revk / "settings_lib.c").read_text(encoding="utf-8")
store = settings[settings.index("const char *\nrevk_settings_store ("):settings.index("void\nrevk_settings_commit (")]
app = (root / "main" / "OpenMic.c").read_text(encoding="utf-8")
helper = app[app.index("static bool\nopenmic_store_settings ("):app.index("/* Recording progress,")]
handler = app[app.index("      /* Save before processing WIFI_ON,"):app.index("      if (openmic_ble_ap_on_requested ())")]
definitions = (revk / "settings.def").read_text(encoding="utf-8")
for key in ("wifi.ssid", "wifi.pass"):
    assert any(key in line and ".live" in line for line in definitions.splitlines()), key

# Use the production JSON parser with portable allocation/logging shims.
(out / "jo.h").write_text((revk / "include" / "jo.h").read_text(encoding="utf-8"), encoding="utf-8")
(out / "jo.c").write_text((revk / "jo.c").read_text(encoding="utf-8"), encoding="utf-8")
(out / "revk.h").write_text('#include <stdint.h>\n#include <stdlib.h>\n#include <ctype.h>\n#include <stdarg.h>\n#include "jo.h"\nint vasprintf(char **, const char *, va_list);\n#define mallocspi malloc\n#define reallocspi realloc\n', encoding="utf-8")
(out / "esp_log.h").write_text("", encoding="utf-8")
fixture = (root / "tools" / "wifi_settings_test.c").read_text(encoding="utf-8")
source = fixture.replace("/* PRODUCTION_STORE */", store).replace("/* PRODUCTION_HELPER */", helper).replace("/* PRODUCTION_HANDLER */", handler)
(out / "test.c").write_text(source, encoding="utf-8")
exe = out / "test.exe"
subprocess.run(["gcc", "-std=gnu11", "-O0", "-g", "-I", str(out), str(out / "test.c"), str(out / "jo.c"), "-o", str(exe)], check=True)
subprocess.run([str(exe)], check=True)
