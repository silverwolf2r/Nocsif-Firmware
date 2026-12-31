# PlatformIO pre-build step: pack the .po files into src/i18n_data.c (only when one of them changed).
import os
import sys

Import("env")  # noqa: F821

sys.path.insert(0, os.path.join(env.subst("$PROJECT_DIR"), "i18n"))  # noqa: F821
import i18n  # noqa: E402

i18n.cmd_build(quiet=True)
