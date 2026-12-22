# Third-Party Notices

SM5MOD's own source code is licensed under the MIT License (see `LICENSE`).
The distributed binary release includes or interacts with the following third-party components:

---

## 1. FFmpeg (`n8.1`) — LGPL v2.1 or later

- **Used in**: `_sm5mod/sm5codecs.dll` (statically linked `libavformat`, `libavcodec`, `libswscale`, `libswresample`, `libavutil`)
- **License**: GNU Lesser General Public License (LGPL) version 2.1 or later (<https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html>)
- **Source**: <https://ffmpeg.org/> (tag `n8.1`, unmodified upstream source)
- **Build Configuration**:
  ```text
  --target-os=mingw32 --arch=x86 --cpu=i686 --disable-shared --enable-static
  --disable-everything --disable-programs --disable-doc --disable-network
  --disable-avdevice --disable-avfilter --disable-hwaccels --disable-dxva2
  --disable-d3d11va --disable-d3d12va --disable-mediafoundation --disable-schannel
  --enable-demuxer='mov,ogg,flac,wav,mp3,matroska'
  --enable-decoder='hevc,aac,vorbis,flac,opus,mp3,pcm_s16le,pcm_s24le,pcm_s32le,pcm_f32le,pcm_u8,adpcm_ima_wav'
  --enable-parser='hevc,aac,vorbis,flac,opus,mpegaudio'
  --enable-protocol=file --disable-debug --extra-cflags='-O2 -msse2 -mfpmath=sse'
  ```
- **Relinking Notice (LGPL §6)**: `sm5codecs.dll` is isolated as a standalone dynamically loaded DLL. Its complete wrapper source (`codecs/codecs_api.h`, `codecs/codecs_ffmpeg.c`) and build rules (`Makefile`) are provided in the SM5MOD repository (<https://github.com/wxhwz/sm5mod>) so users may rebuild and replace `sm5codecs.dll` with any compatible LGPL FFmpeg build.

---

## 2. GNU libiconv — LGPL v2.1 or later

- **Used in**: `_sm5mod/sm5codecs.dll` (statically linked via MinGW-w64)
- **License**: GNU Lesser General Public License (LGPL) version 2.1 or later
- **Source**: <https://www.gnu.org/software/libiconv/>

---

## 3. zlib — zlib License

- **Used in**: `_sm5mod/sm5codecs.dll` (statically linked via MinGW-w64)
- **License**: zlib License (<https://zlib.net/zlib_license.html>)
- **Source**: <https://zlib.net/>

---

## 4. MinGW-w64 Runtime, `winpthreads`, and GCC Runtime (`libgcc`)

- **Used in**: `dinput8.dll`, `_sm5mod/sm5mod.dll`, `_sm5mod/sm5codecs.dll`
- **License**:
  - MinGW-w64 & `winpthreads`: MIT / BSD-3-Clause / Zope Public License (ZPL) 2.1 (<https://www.mingw-w64.org/>)
  - `libgcc`: GPLv3 with the **GCC Runtime Library Exception v3.1** (<https://www.gnu.org/licenses/gcc-exception-3.1.html>)

---

## 5. NVIDIA NGX / DLSS Runtime (Not Bundled)

- `_sm5mod/sm5dlss_host64.exe` dynamically loads NVIDIA's driver-installed `_nvngx.dll` at runtime when DLSS/DLAA is enabled on supported NVIDIA RTX GPUs.
- **No NVIDIA SDK binaries or `_nvngx.dll` files are bundled or redistributed with SM5MOD.** NVIDIA, GeForce RTX, and DLSS are trademarks of NVIDIA Corporation.

---

## 6. Game Trademark & Asset Disclaimer

- *Dynasty Warriors 6* / *Shin Sangoku Musou 5* (*真・三國無双5*) and all related trademarks, characters, and original assets are the property of **KOEI TECMO GAMES CO., LTD.**
- SM5MOD is an unofficial, non-commercial community modification and is not affiliated with or endorsed by KOEI TECMO GAMES CO., LTD. The Core Release package contains no original game files; a legally owned copy of the PC game is required.
