import os

root = r'C:\Users\Carlos\Desktop\Forza Horizon PC\Xbox 360 Runner'
for r, ds, fs in os.walk(root):
    for f in fs:
        if f.endswith(('.cpp', '.hpp', '.cs', '.txt')):
            p = os.path.join(r, f)
            try:
                with open(p, 'r', encoding='utf-8', errors='ignore') as fp:
                    content = fp.read()
                    if '88000000' in content:
                        print(f"Found in {p}")
            except Exception as e:
                pass
