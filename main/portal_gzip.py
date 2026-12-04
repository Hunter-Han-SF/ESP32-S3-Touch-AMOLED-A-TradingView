"""Build the precompressed portal. Identical input leaves the embedded resource untouched."""
import gzip
import io
import pathlib
import sys

source, target = (pathlib.Path(arg) for arg in sys.argv[1:3])
buffer = io.BytesIO()
with gzip.GzipFile(filename="", mode="wb", fileobj=buffer, compresslevel=9, mtime=0) as out:
    out.write(source.read_bytes())
packed = buffer.getvalue()
if not target.exists() or target.read_bytes() != packed:
    target.write_bytes(packed)
