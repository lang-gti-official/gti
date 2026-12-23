"""Remove the saved macro records of the CTest run that ends now.

macro_store_namespace.cmake made the namespace and named it in the environment.
A namespace the caller chose is left alone.
"""
import os
from pathlib import Path
import pwd
import re
import shutil

name = os.environ.get("GTI_TEST_MACRO_CACHE_NAMESPACE", "")
if re.fullmatch("[0-9a-f]{64}", name) and name == os.environ.get("GTI_MACRO_CACHE_NAMESPACE"):
    home = Path(pwd.getpwuid(os.geteuid()).pw_dir)
    for kind in ("producers", "libraries", "expansions"):
        records = home / f".gti-macro-{kind}-v1" / name
        if records.is_dir() and not records.is_symlink():
            shutil.rmtree(records, ignore_errors=True)
