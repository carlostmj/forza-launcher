# Let's inspect the entire function 0x82A41E40 to 0x82A41F88

# Registers entering 0x82A41E40:
# From caller stack or registers:
# In the stack dump:
# [0x7223F2B0] is r1 after stwu r1, -208(r1).
# So caller r1 was 0x7223F2B0 + 208 = 0x7223F380!
# At 0x7223F380, what was saved?
# Let's check what called 0x82A41E40!

# In the stack dump:
# [0x7223F2D8] = 0x8240AC5C (this is an address in default.xex!)
# [0x7223F328] = 0x82449688
# [0x7223F378] = 0x82A4D514 (r12 at fault was 0x82A4D514!)

print("Checking function 0x82A41E40 structure...")
