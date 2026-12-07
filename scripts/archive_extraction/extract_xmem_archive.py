import pathlib, struct, subprocess, sys, zipfile
archive = pathlib.Path(sys.argv[1]); outdir = pathlib.Path(sys.argv[2]); exe = pathlib.Path(sys.argv[3])
outdir.mkdir(parents=True, exist_ok=True)
with zipfile.ZipFile(archive) as z:
    for info in z.infolist():
        out = outdir / pathlib.Path(info.filename).name
        if info.compress_type == 0:
            with archive.open('rb') as f:
                f.seek(info.header_offset); h=f.read(30); n,x=struct.unpack('<HH',h[26:30]); f.seek(info.header_offset+30+n+x); out.write_bytes(f.read(info.compress_size))
        else:
            with archive.open('rb') as f:
                f.seek(info.header_offset); h=f.read(30); n,x=struct.unpack('<HH',h[26:30]); f.seek(info.header_offset+30+n+x); raw=f.read(info.compress_size)
            packed=out.with_suffix(out.suffix+'.lzx'); packed.write_bytes(raw)
            p=subprocess.run([str(exe),str(packed),str(out),str(info.file_size)],capture_output=True,text=True)
            packed.unlink(missing_ok=True)
            if p.returncode: raise RuntimeError(f'{info.filename}: {p.stderr}')
            print(f'{info.filename}: {out.stat().st_size} bytes')
