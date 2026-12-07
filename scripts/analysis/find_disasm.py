import sys

path = r'C:\Users\Carlos\.gemini\antigravity\brain\10d1114d-6a11-478a-a846-c469f94859c3\.system_generated\steps\1894\output.txt'
with open(path, 'r', encoding='utf-8', errors='ignore') as f:
    lines = f.readlines()

for i, l in enumerate(lines):
    if 'Disassembly leading up to fault' in l:
        for j in range(max(0, i - 5), min(len(lines), i + 100)):
            print(lines[j], end='')
        break
