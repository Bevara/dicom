#!/usr/bin/env python3
"""Writes dcm_dict.h, the value representation of each standard data element.

    python3 tools/gen_dict.py > dcm_dict.h          (from the filter's directory)

A data set in implicit VR does not say how its values are represented: the
reader has to know (PS3.6, Registry of DICOM Data Elements). The registry is
taken from pydicom (3.0.2), which generates its own from PS3.6.

Groups 0000 (commands) and 0002 (file meta information, always explicit) are
left out. The repeating groups 50xx and 60xx are stored as 5000 and 6000. An
element whose representation depends on Pixel Representation ("US or SS") is
marked XS; one that may be OW is OW: its value is binary either way.
"""
import pydicom
from pydicom._dicom_dict import DicomDictionary, RepeatersDictionary

entries = {}
for tag, (vr, *_) in DicomDictionary.items():
    if tag >> 16 > 2:
        entries[tag] = vr
for mask, (vr, *_) in RepeatersDictionary.items():
    if mask[:4] in ('50xx', '60xx') and 'x' not in mask[4:]:
        entries[int(mask[:2] + '00' + mask[4:], 16)] = vr

def code(vr):
    if vr == 'US or SS':
        return 'XS'
    if ' or ' in vr:
        return 'OW'
    return vr

entries = {t: code(vr) for t, vr in entries.items() if vr != 'NONE'}
vrs = sorted(set(entries.values()))
groups = sorted({t >> 16 for t in entries})
tags = sorted(entries)

def lines(values, per_line):
    values = list(values)
    return ',\n'.join('\t' + ', '.join(values[i:i + per_line]) for i in range(0, len(values), per_line))

print(f"""/* Written by tools/gen_dict.py from pydicom {pydicom.__version__}: {len(tags)} data elements
 * of PS3.6 and their value representation. Do not edit. */

static const char dict_vr[][3] = {{
{lines((f'"{v}"' for v in vrs), 12)}
}};

/* where the elements of a group start in the two tables below */
static const struct {{ unsigned short group, first; }} dict_group[] = {{""")
print(lines((f'{{0x{g:04X}, {next(i for i, t in enumerate(tags) if t >> 16 == g)}}}' for g in groups), 6) + ',')
print(f"""	{{0xFFFF, {len(tags)}}}
}};

static const unsigned short dict_element[] = {{
{lines((f'0x{t & 0xFFFF:04X}' for t in tags), 16)}
}};

static const unsigned char dict_vr_of[] = {{
{lines((str(vrs.index(entries[t])) for t in tags), 32)}
}};""")
