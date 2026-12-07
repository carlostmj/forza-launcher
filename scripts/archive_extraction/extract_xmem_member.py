import pathlib, struct, subprocess, sys, zipfile
archive = pathlib.Path(sys.argv[1])
member = sys.argv[2]
out = pathlib.Path(sys.argv[3])
exe = pathlib.Path(sys.argv[4])
with zipfile.ZipFile(archive) as z:
    info = z.getinfo(member)
with archive.open('rb') as f:
    f.seek(info.header_offset)
    header = f.read(30)
    name_len, extra_len = struct.unpack('<HH', header[26:30])
    f.seek(info.header_offset + 30 + name_len + extra_len)
    packed = f.read(info.compress_size)
raw = out.with_suffix(out.suffix + '.lzx')
raw.write_bytes(packed)
subprocess.run([str(exe), str(raw), str(out), str(info.file_size)], check=True)
raw.unlink(missing_ok=True)
