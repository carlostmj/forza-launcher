insn = 0x55460FFE
op = (insn >> 26) & 0x3F
rd = (insn >> 21) & 0x1F # rs
ra = (insn >> 16) & 0x1F
sh = (insn >> 11) & 0x1F
mb = (insn >> 6) & 0x1F
me = (insn >> 1) & 0x1F
rc = insn & 1
print(f"op={op} rs=r{rd} ra=r{ra} sh={sh} mb={mb} me={me} rc={rc}")

insn2 = 0x574A083C
op2 = (insn2 >> 26) & 0x3F
rd2 = (insn2 >> 21) & 0x1F
ra2 = (insn2 >> 16) & 0x1F
sh2 = (insn2 >> 11) & 0x1F
mb2 = (insn2 >> 6) & 0x1F
me2 = (insn2 >> 1) & 0x1F
rc2 = insn2 & 1
print(f"op2={op2} rs=r{rd2} ra=r{ra2} sh={sh2} mb={mb2} me={me2} rc={rc2}")
