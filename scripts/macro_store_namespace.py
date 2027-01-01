"""One private namespace of saved native macros for a test or benchmark run.

Saved macros belong to the account, not to HOME or a build directory. A tool
that runs gti or gti_lsp calls isolate() first, so that it neither reads nor
writes the developer's own records and always starts from none. CTest makes its
namespace in tests/macro_store_namespace.cmake and runs this file at the end to
remove it. A namespace the caller chose is used and left alone.
"""
import atexit
import os
from pathlib import Path
import re
import secrets
import shutil

NAME = "GTI_MACRO_CACHE_NAMESPACE"


def remove(name):
    if os.name != "posix" or not re.fullmatch("[0-9a-f]{64}", name):
        return
    import pwd
    home = Path(pwd.getpwuid(os.geteuid()).pw_dir)
    for kind in ("producers", "libraries", "expansions"):
        records = home / f".gti-macro-{kind}-v1" / name
        if records.is_dir() and not records.is_symlink():
            shutil.rmtree(records, ignore_errors=True)


def isolate():
    if NAME not in os.environ:
        name = os.environ[NAME] = secrets.token_hex(32)
        atexit.register(remove, name)


if __name__ == "__main__":
    made = os.environ.get("GTI_TEST_MACRO_CACHE_NAMESPACE", "")
    if made and made == os.environ.get(NAME):
        remove(made)
