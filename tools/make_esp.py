# Writes InnRoomPrivacy.esp (ESL-flagged) - the records the DLL drives:
#   IRP_EvictedFaction  (FACT 0x800)  NPCs currently kept out of a rented room
#   IRP_EvictQuest      (QUST 0x801)  alias 0 "Dest" = where they wait, aliases 1..24 = the evicted NPCs
#   IRP_KeepAwayPackage (PACK 0x802)  Sandbox near alias "Dest", radius 256, only while in IRP_EvictedFaction
# Layouts copied from vanilla Skyrim.esm records (MQ104HrongarSandboxAwayScene, dunBlindCliffMelkaGoAheadPKG,
# CRTwinsPostQuestHangOut, DialogueFollower).
import struct, sys
SLOTS = 24
FID_FACT, FID_QUST, FID_PACK = 0x01000800, 0x01000801, 0x01000802

def sub(t, d):
    return t.encode() + struct.pack('<H', len(d)) + d
def z(s):
    return s.encode('latin1') + b'\0'
def rec(t, fid, body, flags=0):
    return t.encode() + struct.pack('<IIIIHH', len(body), flags, fid, 0, 44, 0) + body
def grup(label, recs):
    data = b''.join(recs)
    return b'GRUP' + struct.pack('<I', 24 + len(data)) + label.encode() + struct.pack('<iIHH', 0, 0, 0, 0) + data

fact = rec('FACT', FID_FACT,
    sub('EDID', z('IRP_EvictedFaction')) +
    sub('DATA', struct.pack('<I', 1)) +                       # hidden from player
    sub('CRVA', bytes.fromhex('0101000000000000000000000000000000000000')) +
    sub('VENV', bytes(12)))

q = sub('EDID', z('IRP_EvictQuest'))
q += sub('FULL', z('Inn Room Privacy'))
q += sub('DNAM', struct.pack('<HBBII', 0x0001, 90, 0, 0, 0))   # start game enabled, priority 90
q += sub('NEXT', b'')
q += sub('ANAM', struct.pack('<I', SLOTS + 1))
def alias(i, name, pack):
    a = sub('ALST', struct.pack('<I', i)) + sub('ALID', z(name)) + sub('FNAM', struct.pack('<I', 0x2))  # optional
    if pack:
        a += sub('ALPC', struct.pack('<I', FID_PACK))
    return a + sub('VTCK', struct.pack('<I', 0)) + sub('ALED', b'')
q += alias(0, 'Dest', False)
for i in range(1, SLOTS + 1):
    q += alias(i, 'Evictee%02d' % i, True)
qust = rec('QUST', FID_QUST, q)

# condition: GetInFaction(IRP_EvictedFaction) == 1, run on subject
ctda = struct.pack('<B3sfHHIIIIi', 0x00, b'\0\0\0', 1.0, 71, 0, FID_FACT, 0, 0, 0, -1)
p = sub('EDID', z('IRP_KeepAwayPackage'))
p += sub('PKDT', bytes.fromhex('0000000012000261fffe0000'))
p += sub('PSDT', bytes.fromhex('ffff00ffff00000000000000'))
p += sub('CTDA', ctda)
p += sub('QNAM', struct.pack('<I', FID_QUST))
p += sub('PKCU', struct.pack('<III', 12, 0x0001C254, 10))      # template: Sandbox
p += sub('ANAM', z('Location')) + sub('PLDT', struct.pack('<iiI', 8, 0, 256))   # near alias 0 "Dest", 256 units
bools = [0, 1, 0, 1, 1, 1, 1, 0, 0, 0]                          # as vanilla MQ104HrongarSandboxAwayScene
for b in bools:
    p += sub('ANAM', z('Bool')) + sub('CNAM', bytes([b]))
p += sub('ANAM', z('Float')) + sub('CNAM', struct.pack('<f', 50.0))
for u in (0x00, 0x0e, 0x01, 0x03, 0x04, 0x05, 0x06, 0x1f, 0x07, 0x19, 0x1b, 0x1d):
    p += sub('UNAM', bytes([u]))
p += sub('XNAM', bytes([0x20]))
for t in ('POBA', 'POEA', 'POCA'):
    p += sub(t, b'') + sub('INAM', bytes(4)) + sub('PDTO', bytes(8))
pack = rec('PACK', FID_PACK, p)

hdr = sub('HEDR', struct.pack('<fII', 1.71, 3, 0x803))
hdr += sub('CNAM', z('tonycubed2'))
hdr += sub('SNAM', z('Inn Room Privacy - records driven by InnRoomPrivacy.dll'))
hdr += sub('MAST', z('Skyrim.esm')) + sub('DATA', bytes(8))
tes4 = rec('TES4', 0, hdr, flags=0x200)   # ESL flag

out = tes4 + grup('FACT', [fact]) + grup('QUST', [qust]) + grup('PACK', [pack])
open(sys.argv[1], 'wb').write(out)
print('wrote', sys.argv[1], len(out), 'bytes')
