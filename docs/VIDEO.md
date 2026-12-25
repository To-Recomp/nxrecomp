# Video: NVDEC and VIC

Games that play movies (Unity with CRIWARE Sofdec, for instance) decode VP9 on the Tegra X1's NVDEC engine and convert the
pictures with VIC. `nxrecomp` runs both engines in software:

```
nvhost-nvdec / nvhost-vic  SUBMIT ioctl (host1x command buffers)
        |  Host1xStream  (runtime/src/video/host1x.cpp)      SETCL / INCR / NONINCR / MASK / IMM, THI_METHOD0/1
        v
  NVDEC engine (video/nvdec.cpp)  --- vp9_header.cpp --->  libvpx  ---> picture store (keyed by nvmap handle + offset)
  VIC engine   (video/vic.cpp)    <--- the picture of the slot's surface --- converts into the output surface (NV12 or RGBA,
                                                                           pitch linear or block linear)
```

## Requirements

libvpx is loaded at run time (`dlopen` / `LoadLibrary`), there is no build dependency. Without it NVDEC submissions are
still accepted but the movies stay black, and one line says so on stderr.

| System | Package | Library searched |
|---|---|---|
| Fedora | `libvpx` | `libvpx.so.12` ... `libvpx.so` |
| Debian / Ubuntu | `libvpx9` (or the soname of your release) | same |
| Windows, MSYS2 UCRT64 | `pacman -S mingw-w64-ucrt-x86_64-libvpx` | `libvpx-1.dll` (next to `toe_switch.exe` or on `PATH`) |

`NXRT_LIBVPX=<path>` loads that file instead. The API declarations are libvpx's public headers (`runtime/third_party/vpx`, BSD).

## What the hardware is given, and what is rebuilt

NVDEC does not read a VP9 frame as stored in a `.webm`. The application parses the headers itself and hands the engine a
*picture info* block (frame size, flags, quantizer, loop filter, segmentation, tile layout), a *probability table* (the
probabilities after the compressed header's deltas) and only the **tile data**. `vp9_header.cpp` writes a normal VP9 frame
back from those: the uncompressed header, and a compressed header that carries the probability deltas against the frame
context libvpx holds (kept in step with the table, so a key frame resets it, a hidden frame uses its own context, ...). The
frame is always declared "frame parallel, refresh frame context", so libvpx never adapts probabilities itself: the table is
authoritative. Layouts: picture info 0x100 bytes (frame size at 0x60, flags at 0x68, quantizer at 0x72, tile log2 at 0x7E,
segmentation at 0x80, loop filter at 0xE4), probability table 0xEA0 bytes, registers (`method` = register offset / 4):
codec 0x80, execute 0xC0, picture info 0x101, bitstream 0x102, probability table 0x170, surfaces 0x10C (last, golden, altref,
current) and 0x11D (chroma).

* **References.** The picture info does not say which of VP9's eight reference slots a frame uses; it names the surfaces
  (last, golden, altref, current). Surfaces are mapped onto slots by identity: `(nvmap handle, offset)`, *not* the device
  address, which changes with every `MAP_CMD_BUFFER` / submission (the kernel pins the targets of a submission's relocations
  itself, and so does `nvdrv.cpp`).
* **Hidden frames.** Whether a frame is shown is known only from the *next* frame's `last frame shown` flag, and libvpx needs
  it before decoding (motion vector prediction depends on it). A frame is therefore decoded when the next one arrives, or at
  once when VIC asks for its surface (VIC converts only frames that are shown).
* **Skipped after an error.** libvpx refuses frames after a decode error until a key frame; they are skipped quietly and VIC
  keeps showing the last picture.

## VIC

The configuration block (method 0x708) gives the output format, size, layout and block height; slot 0..7 name the input
surface. Supported outputs: `A8B8G8R8` and its relatives, `Y8__V8U8_N420` (NV12 plane pair), pitch linear or block linear
(Tegra X1 GOB swizzle, block height from the configuration). One slot, the whole picture scaled to the whole surface, BT.709
(BT.601 below 720 lines) limited range; blending, filters and the colour matrices of the block are not applied.

## Limits

* VP9 profile 0 (8-bit 4:2:0) only; H.264 / VP8 / H.265 are not decoded.
* An even motion vector probability that differs from libvpx's current one cannot be written (the format only carries odd
  values): the nearest odd value is used, and the frame may decode wrongly. Never observed on the Tales of Eternia movies.
* The interpolation filter is written as the 2-bit literal the specification defines from the type the picture info holds
  (regular/smooth swapped); a wrong guess changes the prediction slightly but cannot desynchronise the parse.
* Probability adaptation counters are not produced (NVDEC's context counter buffer stays untouched).

## Debugging

* `--log-services` prints every engine register write, each frame's header fields and VIC executions.
* `NXRT_VIDEO_DUMP=<dir>` writes every decoded picture's luma plane as a PGM file.
