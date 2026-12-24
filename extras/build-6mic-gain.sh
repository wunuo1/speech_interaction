#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
# Embed the source in the executable; use isolated Python, not the working directory.
python3 - <<'PY' | cc -O2 -Wall -Wextra -x c - $(python3-config --embed --cflags --ldflags) -o 6mic-gain
from pathlib import Path
src=Path('6mic-gain.py').read_bytes()
compile(src,'6mic-gain.py','exec')
print('#include <Python.h>')
print('static char program[] = {' + ','.join(map(str,src)) + ',0};')
print(r'''
int main(int argc, char **argv) {
    char *args[] = {argv[0], "-I", "-c", program, argc == 2 ? argv[1] : "help", NULL};
    return Py_BytesMain(5, args);
}
''')
PY
