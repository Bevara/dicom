# dicom
This filter reads DICOM images (.dcm) and outputs one of their frames, the first by default: native
and RLE pixels decoded, JPEG, JPEG-LS and JPEG 2000 ones passed to their
decoder. Grey frames leave as 16-bit grey, for the greywin filter to window.

## What it does, and what it leaves to other filters

The filter reads the file - the file meta information, the data set in any
of the four uncompressed transfer syntaxes (implicit VR little endian,
explicit VR little and big endian, deflated), sequences of undefined length
included - and the attributes of the Image Pixel module. Then:

| Transfer syntax | Frame | Goes to |
|---|---|---|
| uncompressed, RLE Lossless | decoded here | the output, or `greywin` |
| JPEG baseline, extended (12 bits), lossless | the codestream | `libjpegxt` |
| JPEG-LS lossless, near-lossless | the codestream | `libcharls` |
| JPEG 2000, HTJ2K | the codestream | `openjpeg` |

Colour leaves as 8-bit RGB: planar frames are interleaved, YBR_FULL and
YBR_FULL_422 are converted, PALETTE COLOR goes through its tables. Grey
(MONOCHROME1, MONOCHROME2) leaves as 16-bit grey with the stored values as
they are, and with what a display needs as pid properties: `BitsStored`,
`PixelSigned`, `RescaleSlope`, `RescaleIntercept`, the first `WindowCenter`
and `WindowWidth`, `VOILUTFunction`, `GreyInverted`. The `greywin` filter
turns that into RGB; the session inserts it by itself. A compressed grey
frame carries the same properties, and its 16-bit grey pixel format asks the
decoder for all its bits.

A page therefore names the modules the file needs, for instance
`with="dicom_1;greywin_1;openjpeg_1"`. `libcharls_1` loads only with the
full solver, so JPEG-LS files need `using="mm_solver_<version>"`; the others
work with both solvers.

GPAC has no 16-bit grey pixel format and no JPEG-LS codec identifier: this
filter, `greywin` and the three decoders share them by value,
`GF_4CC('G','R','1','6')` and `GF_4CC('j','l','s',' ')`.

## Metadata

The attributes of the file go to the page with the frame: the output pid
carries a string property, `Metadata`, a JSON object that `metadata()` of the
universal tags returns (solvers mm_solver_minimal_1.0.4 and mm_solver_1.0.11
onwards; older ones ignore the property):

```json
{ "common": { "date": "2026-01-02T09:30:15.250000+01:00", "make": "...",
              "model": "...", "width": 64, "height": 48, "contents": 1 },
  "dicom":  { "00100010": { "vr": "PN", "Value": [{ "Alphabetic": "Dupré^Zoé" }] }, ... },
  "blobs":  [ { "name": "dicom/00283010/0/00283006", "size": 2048 } ] }
```

- `dicom` is the DICOM JSON model of PS3.18 Annex F, for the whole data set
  but the file meta information (group 0002), group lengths and the pixel
  data. Private elements are given under their tag, as the model has it.
- Binary values (OB, OW, OF, OD, OL, OV, UN) and numeric values over 1 KB
  are not given: `blobs` lists them, by tag path and size.
- `common` has what the file says without interpretation: the date of the
  acquisition (else of the content, else of the study), with its time zone
  only if the file gives one, the make and model of the device, the size of
  a frame and the number of frames. DICOM has no title or author, so
  `common` has none.
- Text in ASCII, ISO 8859-1 (`ISO_IR 100`) or UTF-8 (`ISO_IR 192`) is
  converted here. Any other character set - the other ISO 8859 parts,
  ISO 2022 with escape sequences (Japanese, Korean, Chinese), GB18030, GBK -
  leaves as `{"vr", "raw", "charset"}`, one character per byte, and the tag
  converts it with the browser's decoders: the module carries no conversion
  tables. A page that calls the solver directly gets these raw values.
- An element of undefined VR in implicit VR files is given the VR of the
  dictionary (5,086 elements, PS3.6 as pydicom 3.0.2 has it,
  `tools/gen_dict.py`); an unknown one, private ones included, goes to
  `blobs` as UN.

Checked against pydicom 3.0.2 (`Dataset.to_json_dict()`) on the eighteen
files below and on ten written for it by
`test_signals/tools/gen_dicom_metadata_samples.py` (invented people and
devices, in UTF-8, Latin-1, Cyrillic, Japanese with and without
half-width katakana, Korean, GB18030, implicit VR, big endian, several
frames): the same elements and values, the only difference being that an
empty value in a list is `null` here, as PS3.18 says, where pydicom writes
`""`. The texts in the other character sets are checked through the tag
(`test-player/metadata.js`). The JSON writer was also run natively with
AddressSanitizer and UndefinedBehaviorSanitizer on 700 damaged copies: no
fault, and valid JSON whenever the file was accepted.

## Contents, and choosing one

The contents of a file are its frames, as many as it says or, if it is cut
short, as many as it has, with Frame Time as their duration. A frame of
encapsulated data is found by the Extended Offset Table, then by the Basic
Offset Table, when they point at fragments; else it is the fragment of its
rank when there are as many fragments as frames (always for RLE), or the next
one after an end-of-image marker.

Checked against pydicom 3.0.2 on 1067 frames, native, RLE, JPEG and JPEG 2000,
in one or several fragments, with and without tables: the same bytes, but for
8-bit YBR_FULL_422, whose colours are at most 2 levels apart.

The filter tells it to the page in the member `contents` of the JSON text it
sets as `Metadata` (`meta_json.h`): `contents()` of the universal tags returns
it as a list, and `item="3"` or `select(3)` chooses. Items are counted from 1.
The argument of the filter is `item`; without it, or with 0, the output is
what it always was. One that the file does not have gives no picture, and
`"item": 0` in the text. It takes the full
solver 1.0.14 and the universal tags 1.0.13, or later ones.

## Limits

- **One frame at a time.** A multi-frame file (a cine loop, a series in an
  enhanced object) shows its first frame, or the one chosen (above); it does
  not play. The window of the file is that of all its frames: those an enhanced
  object gives frame by frame are not read.
- Compressed PALETTE COLOR frames are refused.
- Frames larger than 512 MB once decoded are refused (the module has a
  32-bit address space).
- A damaged JPEG-LS frame stops `libcharls` instead of being refused: CharLS
  reports errors by throwing, and that module has no C++ runtime to catch
  them.

## Verification

Eighteen files from `test_signals/tools/gen_dicom_samples.py`, one per
transfer syntax and photometric interpretation (the project's test card,
written by pydicom, converted and compressed by DCMTK 3.7.1 and OpenJPEG; no
patient data):

| Checked | Against | Result |
|---|---|---|
| native and RLE pixels, 10 files | pydicom 3.0.2 | identical |
| the displayed pictures, 15 files | DCMTK `dcm2img` (`+Wi 1`, or `+Wm` without a window) | identical pixel for pixel, except JPEG baseline (within 3/255) and 12-bit extended (within 1/255): two inverse DCTs |
| lossless JPEG, JPEG-LS and JPEG 2000 | the uncompressed file | identical |
| JPEG 2000, HTJ2K (DCMTK's free edition does not decode them) | Pillow (OpenJPEG) | identical |

The YBR_FULL conversion and the window's rounding, which the standard leaves
open, follow DCMTK's arithmetic, so that the two give the same pixels. The
reader was also run, built natively with AddressSanitizer and
UndefinedBehaviorSanitizer, on 7,200 damaged copies of these files (bytes
changed, files truncated, lengths blown up): no fault.

## Requirements

[CMake](https://cmake.org/) is used as a build system. To install it, follow
[Debian build instructions](developing_in_debian.md).

[Emscripten SDK](https://emscripten.org/) is required for building
WebAssembly artifacts. To install it, follow the
[Download and Install](https://emscripten.org/docs/getting_started/downloads.html)
guide:

```bash
cd $OPT

# Get the emsdk repo.
git clone https://github.com/emscripten-core/emsdk.git

# Enter that directory.
cd emsdk

# Download and install the latest SDK tools.
./emsdk install latest

# Make the "latest" SDK "active" for the current user. (writes ~/.emscripten file)
./emsdk activate latest
```

## Building the accessor

```bash
# Setup EMSDK and other environment variables. In practice EMSDK is set to be
# $OPT/emsdk.
source $OPT/emsdk/emsdk_env.sh

# Assuming you are in the root level of the cloned repo :
emcmake cmake .
emmake make
```

Once built, you can use and distribute dicom_1.wasm with your universal tags.

## Documentation

For more details, please visit our documentation at https://bevara.com/documentation/develop/.
