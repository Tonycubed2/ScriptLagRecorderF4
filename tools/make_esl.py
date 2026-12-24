# Writes ScriptLagRecorder.esl: one holotape, "Lag Recorder" (NOTE 0x800, type Program), that opens the window.
# Record layout as in xEdit's Fallout 4 definitions (wbDefinitionsFO4.pas, NOTE) and Fallout4.esm's own holotapes.
import struct, sys

def sub(tag, data):
    return tag.encode() + struct.pack('<H', len(data)) + data

def z(text):
    return text.encode('cp1252') + b'\0'

def record(tag, flags, formid, body):
    # type, size, flags, form id, version control (4), form version 131, unknown
    return tag.encode() + struct.pack('<IIIIHH', len(body), flags, formid, 0, 131, 0) + body

def group(label, records):
    body = b''.join(records)
    return b'GRUP' + struct.pack('<I', 24 + len(body)) + label.encode() + struct.pack('<iI', 0, 0) + struct.pack('<HH', 0, 0) + body

FALLOUT4 = 0x00000000  # master index 0
tape = b''.join([
    sub('EDID', z('SLR_LagRecorderHolotape')),
    sub('OBND', struct.pack('<6h', -3, -3, 0, 3, 3, 1)),
    sub('PTRN', struct.pack('<I', FALLOUT4 | 0x0995A5)),      # transform, as the game's holotapes
    sub('FULL', z('Lag Recorder')),
    sub('MODL', z('Props\\Holotape_Prop.nif')),
    sub('YNAM', struct.pack('<I', FALLOUT4 | 0x0BBFA8)),      # pick up sound, as the game's holotapes
    sub('ZNAM', struct.pack('<I', FALLOUT4 | 0x0BBFA9)),      # put down sound
    sub('DNAM', bytes([2])),                                  # Program
    sub('DATA', struct.pack('<If', 0, 0.0)),                  # value 0, weight 0
])
notes = [record('NOTE', 0, 0x01000800, tape)]

header = b''.join([
    sub('HEDR', struct.pack('<fII', 1.0, len(notes), 0x801)),
    sub('CNAM', z('tonycubed2')),
    sub('SNAM', z('Script and DLL Lag Recorder: the Lag Recorder holotape opens its window.')),
    sub('MAST', z('Fallout4.esm')),
    sub('DATA', struct.pack('<Q', 0)),
])
out = record('TES4', 0x200, 0, header) + group('NOTE', notes)   # 0x200: light plugin (ESL)
open(sys.argv[1], 'wb').write(out)
print(len(out), 'bytes')
