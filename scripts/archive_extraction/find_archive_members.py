import argparse
import pathlib
import zipfile

parser = argparse.ArgumentParser(description="Find selected Forza assets inside media ZIP archives.")
parser.add_argument("media_root", type=pathlib.Path, help="Path to the game's media directory")
args = parser.parse_args()
root = args.media_root
for zpath in root.rglob('*.zip'):
    try:
        with zipfile.ZipFile(zpath) as z:
            for info in z.infolist():
                n=info.filename.lower()
                if 'dialoguescript_' in n or 'radio_vo_' in n or 'satnav_' in n or '1-car_321_and_postrace' in n:
                    print(f'{zpath.relative_to(root)}\t{info.filename}\t{info.file_size}\t{info.compress_type}')
    except Exception as e:
        print('ERROR',zpath,e)
