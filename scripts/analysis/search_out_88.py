path = r'C:\Users\Carlos\.gemini\antigravity\brain\10d1114d-6a11-478a-a846-c469f94859c3\.system_generated\steps\2091\output.txt'
with open(path, 'r', encoding='utf-8', errors='ignore') as f:
    for line in f:
        if '8800' in line or '882B' in line:
            print(line.strip())
