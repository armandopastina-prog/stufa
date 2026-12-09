# Legge OTA_PASSWORD da src/config.h e la passa a espota (--auth),
# cosi' la password resta solo in config.h.
import os
import re

Import("env")  # noqa: F821

config = os.path.join(env.subst("$PROJECT_SRC_DIR"), "config.h")  # noqa: F821
with open(config, encoding="utf-8", errors="ignore") as f:
    m = re.search(r'^\s*#define\s+OTA_PASSWORD\s+"([^"]*)"', f.read(), re.M)
if not m or not m.group(1):
    print("ATTENZIONE: OTA_PASSWORD vuota in config.h, caricamento OTA senza password")
else:
    env.Append(UPLOAD_FLAGS=["--auth=" + m.group(1)])  # noqa: F821
