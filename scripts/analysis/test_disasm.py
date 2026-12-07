insn = 0x574A083C
op = (insn >> 26) & 0x3F
rs = (insn >> 21) & 0x1F
ra = (insn >> 16) & 0x1F
sh = (insn >> 11) & 0x1F
mb = (insn >> 6) & 0x1F
me = (insn >> 1) & 0x1F
rc = insn & 1

print(f"op={op} rs=r{rs} ra=r{ra} sh={sh} mb={mb} me={me} rc={rc}")

def ppc_mask32(mb, me):
    mask = 0
    if mb <= me:
        for i in range(mb, me + 1):
            mask |= (1 << (31 - i))
    else:
        m1 = 0
        for i in range(0, me + 1):
            m1 |= (1 << (31 - i))
        m2 = 0
        for i in range(mb, 32):
            m2 |= (1 << (31 - i))
        mask = m1 | m2
    return mask

mask = ppc_mask32(mb, me)
print(f"mask = 0x{mask:08X}")
