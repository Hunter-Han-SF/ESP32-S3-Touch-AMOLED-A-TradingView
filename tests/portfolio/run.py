"""Exercise the integer portfolio valuation on the host."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
with tempfile.TemporaryDirectory() as work:
    exe = Path(work) / ('portfolio.exe' if os.name == 'nt' else 'portfolio')
    subprocess.run([os.environ.get('CC', 'gcc'), '-std=c17', '-Wall', '-Wextra', '-Werror',
                    '-I', root / 'tests/store/include', '-I', root / 'main',
                    root / 'tests/portfolio/test_portfolio_summary.c', '-lm', '-o', exe], check=True)
    subprocess.run([exe], check=True)
