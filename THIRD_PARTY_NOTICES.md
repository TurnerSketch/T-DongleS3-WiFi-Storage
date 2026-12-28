# Third-party notices

The project's own firmware, documentation and helper scripts are released under
the MIT License (see [LICENSE](LICENSE)). The files and dependencies listed
below come from third parties and remain under their own licenses.

## LilyGO T-Dongle S3 examples — `esp_lcd_st7735`

- Files: `main/esp_lcd_st7735.c`, `main/esp_lcd_st7735.h`
- Source: <https://github.com/Xinyuan-LilyGO/T-Dongle-S3>
  (`examples/factory_screen/esp_lcd_st7735.c` and `.h`)
- License: MIT

```text
MIT License

Copyright (c) 2022 Xinyuan-LilyGO

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## Adafruit GFX Library — `font5x7.h`

- File: `main/font5x7.h` (5x7 ASCII glyph data extracted from `src/glcdfont.c`)
- Source: <https://github.com/adafruit/Adafruit-GFX-Library>
- License: BSD 2-Clause

```text
BSD 2-Clause License

Copyright (c) 2012 Adafruit Industries.  All rights reserved.  SPDX-License-Identifier: BSD-2-Clause

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

- Redistributions of source code must retain the above copyright notice,
  this list of conditions and the following disclaimer.
- Redistributions in binary form must reproduce the above copyright notice,
  this list of conditions and the following disclaimer in the documentation
  and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
```

## Other files in this repository

- `main/font_cyr.h` (Cyrillic 5x7 glyphs) is original project data and is
  covered by the project MIT License.

## Build-time and runtime dependencies (not vendored here)

These components are downloaded by the ESP-IDF Component Manager / Python
packaging tools when building or using the project; each remains under its own
license:

- **ESP-IDF 5.x** — Apache-2.0; individual components may carry other
  permissive licenses (see the headers of the corresponding IDF files).
  Includes TinyUSB (MIT), NimBLE (Apache-2.0), FatFs (FatFs license),
  lwIP (BSD-3-Clause) and others.
- **`espressif/esp_tinyusb` 2.4.0** — Apache-2.0.
- **`espressif/tinyusb` 0.21.0~6** — MIT.
- **`bleak`** (Python package used by `tools/ble_upload.py`) — MIT.
