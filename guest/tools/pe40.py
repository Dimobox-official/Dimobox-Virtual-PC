# Win95/98 не запускают PE с версией подсистемы выше 4.0: исправить заголовок после link.exe
import struct, sys
p = sys.argv[1]
b = bytearray(open(p, 'rb').read())
pe = struct.unpack_from('<I', b, 0x3C)[0]
opt = pe + 24
struct.pack_into('<HH', b, opt + 40, 4, 0)   # MajorOperatingSystemVersion
struct.pack_into('<HH', b, opt + 48, 4, 0)   # MajorSubsystemVersion
struct.pack_into('<I', b, opt + 64, 0)       # CheckSum
open(p, 'wb').write(b)
