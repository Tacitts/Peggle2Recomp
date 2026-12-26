# Third-Party Licenses

Peggle 2 Recompiled uses the following third-party software and assets. When distributing release
builds, include this file alongside `LICENSE`.

---

## Xelu's Free Controller & Keyboard Prompts (CC0 1.0)

Dark keyboard artwork by Nicolae Berbece (Xelu), embedded in `runtime/prompt_keys_xelu.inc`.
[Source](https://thoseawesomeguys.com/prompts/) and [CC0 dedication](https://creativecommons.org/publicdomain/zero/1.0/).

---

## Dear ImGui (MIT License)

Used for the start screen, `F1` settings overlay, `F2`/`F3` HUD, and achievement pop-ups
(`third_party/imgui`, v1.91.5).

```
The MIT License (MIT)

Copyright (c) 2014-2024 Omar Cornut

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

---

## Roboto Medium Font (Apache License 2.0)

Embedded as `runtime/font_roboto_medium.inc` for UI text rendering.

```
Copyright 2011 Google Inc. All Rights Reserved.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
```

---

## XenonRecomp & XenosRecomp (MIT License)

Static PowerPC and Xenos shader recompilers (`third_party/XenonRecomp`, `third_party/XenosRecomp`).
See `third_party/XenonRecomp/LICENSE.md` and `third_party/XenosRecomp/LICENSE.md` for full text.

---

## FFmpeg (LGPL v2.1+ / GPL)

`libavcodec` and `libavutil` are used for XMA audio decoding (`runtime/xma.cpp`).
See https://ffmpeg.org/legal.html for license terms.

---

## zlib (zlib License)

Used for native `inflate()` acceleration (`runtime/zlib_native.cpp`).
See https://zlib.net/zlib_license.html for license terms.

---

## DirectX Shader Compiler (University of Illinois Open Source License)

`dxcompiler.dll` / `dxil.dll` (Windows) and `libdxcompiler.so` / `libdxcompiler.dylib` (Linux/macOS)
are redistributed to compile translated HLSL shaders to DXIL/SPIR-V at runtime.
See https://github.com/microsoft/DirectXShaderCompiler/blob/main/LICENSE.TXT.

---

## Recomp Achievements SDK (Recomp Achievements License 1.0 / MIT)

Optional native Xbox 360 achievement bridge for RecompLauncher (`third_party/RecompAchievements/sdk`),
which bundles `rcheevos` (MIT License) and `cJSON` (MIT License).
See https://github.com/elripalda/RecompAchievements/blob/main/LICENSE.

---

## peggle2-nx (GPL-3.0)

PS4 Magical Masters DLC conversion logic, Windy & Jimmy power reimplementations, and P2HD atlas pack
format adapted from `ChanseyIsTheBest/peggle2-nx` (`runtime/dlc/`, `runtime/ps4/`, `runtime/hd_pack.cpp`).
See https://github.com/ChanseyIsTheBest/peggle2-nx (GPL-3.0).

---

## nlohmann/json (MIT License)

Header-only JSON library (`third_party/XenonRecomp/thirdparty/tomlplusplus/vendor/json.hpp`) used by
the PS4 DLC archive builder (`runtime/ps4/dlc_builder.cpp`).

---

## xxHash (BSD 2-Clause License)

Fast non-cryptographic hashing (`third_party/XenosRecomp/thirdparty/xxHash`) used for 1080p HD atlas
matching (`runtime/hd_pack.cpp`, `runtime/ps4/hd_builder.cpp`).

---

## SDL2 (zlib License)

Used for controller input on Windows (statically linked), Linux and macOS, plus windowing, Vulkan surface creation and audio output on Linux and macOS
builds (`runtime/render_vk.cpp`, `runtime/audio.cpp`, `runtime/input.cpp`).
See https://www.libsdl.org/license.php.
