#!/usr/bin/env python3
"""Generate offline identifier tables from SPDX license-list-data v3.29.0 JSON.

Download json/licenses.json and json/exceptions.json from the pinned upstream
release, then pass their directory and the output header. No network at build
or publication time, and no license texts are copied into the compiler.
"""
import hashlib
import json
from pathlib import Path
import sys


def generate(directory):
    result = ('// SPDX License List 3.29.0 identifiers, including deprecated identifiers.\n'
              '// Source: https://github.com/spdx/license-list-data/tree/v3.29.0/json\n'
              '// Identifier facts only; no license texts. Regenerate with\n'
              '// scripts/generate_spdx_ids.py.\n'
              '#pragma once\n\n#include <string_view>\n\n'
              'namespace lang::driver::detail {\n// clang-format off\n')
    for filename, key, field, name in [
        ('licenses.json', 'licenses', 'licenseId', 'spdxLicenses'),
        ('exceptions.json', 'exceptions', 'licenseExceptionId', 'spdxExceptions'),
    ]:
        data = (directory / filename).read_bytes()
        parsed = json.loads(data)
        if parsed['licenseListVersion'] != '3.29.0':
            raise ValueError('Expected SPDX License List 3.29.0')
        result += '// ' + filename + ' SHA-256: ' + hashlib.sha256(data).hexdigest() + '\n'
        result += 'inline constexpr std::string_view ' + name + '[] = {\n'
        result += ''.join('    "' + value + '",\n' for value in
                          sorted({entry[field].lower() for entry in parsed[key]}))
        result += '};\n'
    return result + '// clang-format on\n} // namespace lang::driver::detail\n'


if __name__ == '__main__':
    Path(sys.argv[2]).write_text(generate(Path(sys.argv[1])), encoding='utf-8')
