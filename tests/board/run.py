"""Exercise board orientation, touch coordinates, GPIO timing and dark-screen policy."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
with tempfile.TemporaryDirectory() as work:
    exe = Path(work) / ('board.exe' if os.name == 'nt' else 'board')
    subprocess.run([os.environ.get('CC', 'gcc'), '-std=c17', '-Wall', '-Wextra', '-Werror',
                    '-I', root / 'tests/store/include', '-I', root / 'main',
                    root / 'tests/board/test_input.c', '-lm', '-o', exe], check=True)
    subprocess.run([exe], check=True)
