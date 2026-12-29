# AssetStudio Native — Third-Party Licenses

> Phase 0 audit inventory. No legal advice; exact license texts/NOTICE files must be bundled in
> Phase 7. SPDX identifiers below were checked against local `LICENSE`/copyright files in
> `../ref-linux-port`, the host system `/usr/share/doc/*/copyright` files, or the upstream
> license files fetched during this audit where noted. Verify again against pinned versions
> before release.

## 1. Upstream Reference Projects

| Project | Role in this rewrite | SPDX license | Source / notes |
| --- | --- | --- | --- |
| `fiseleo/assetstudio-LinuxMod` (`linux-port`) | Primary functional reference (`../ref-linux-port`) | `MIT` | `../ref-linux-port/LICENSE` (© Radu 2016, Perfare 2016–2020, Razmoth 2022); local repo `LICENSE` is MIT (© 2026 afiseleo). Preserve notices when reusing code. |
| `Perfare/AssetStudio` | Original project / format lineage | `MIT` | Upstream LICENSE (© Radu 2016, Perfare 2016–2020), confirmed via repo history notes and upstream LICENSE. |
| `Razviar/assetstudio` | Unity format-update research reference only | `MIT` | Upstream LICENSE (same MIT lineage + Razmoth 2022). Do not import its Windows project architecture (`REWRITE_PLAN.md` §2). |
| `aelurum/AssetStudioMod` | Reference source listed in `REWRITE_PLAN.md` | `MIT` | Upstream LICENSE (© Radu 2016, Perfare 2016–2022, aelurum 2021–2026). |
| `K0lb3/UnityPy` | Reference; source of the `lzma.tpk` type-tree database (MIT) | `MIT` | Upstream LICENSE (© K0lb3 2019–2026); ref README credits UnityPy (MIT). |
| `AssetRipper/TypeTreeDumps` | Release type-tree dumps powering the TPK | `MIT` | `../ref-linux-port/README.md` states MIT; raw `LICENSE` path returned 404 during audit — verify license file before redistribution. |
| `AssetRipper/Tpk` | TPK file format used by `AssetStudio/Resources/lzma.tpk` | `MIT` | Same README attribution; verify upstream license file before redistribution. |
| `Unity-Technologies/UnityDataTools` | Reference/test fixtures (`testdata/` provenance) | `Unity Companion License` (not an SPDX OSI ID) | `LICENSE.md` checked upstream: Unity Technologies © 2022, Unity Companion License for Unity-dependent projects; do not treat as permissive code dependency; review before redistributing fixtures. |
| `RazTools/Studio` | Lineage credit in ref README | Not audited | Not a direct dependency; verify if any code is reused. |
| `AXiX-official/Studio` | Research source for the Unity 6000 shader fix (`UNITY_6000_FIXES.md`) | Not recorded in audited files | No code imported directly in this audit; verify license before copying any code. |

## 2. Reference-Native Libraries / Tools Carried from `linux-port`

| Component | Version / artifact in ref | SPDX license | Notes |
| --- | --- | --- | --- |
| `vkd3d-shader` | vkd3d 2.1 + `linux/vkd3d-sm1-instructions.patch` (LGPL-2.1 per ref docs; upstream `COPYING` is LGPL-2.1 **or later**) | `LGPL-2.1-or-later` | Dynamically loaded (`libvkd3d-shader.so`); local modifications are under the same license; provide source + patch and allow library replacement if redistributed. |
| `SPIRV-Cross` | `vulkan-sdk-1.4.357.0` (`libspirv-cross-c-shared.so`) | `Apache-2.0` | Include LICENSE/NOTICE and mark modifications; dynamic shared library. |
| `glslang` | 16.6.0 (`libglslang.so`, C interface only) | `BSD-3-Clause`, `BSD-2-Clause`, `MIT`, `Apache-2.0` (per-file); LICENSE.txt also includes `GPL-3.0-only WITH Bison-exception-2.2` text for Bison files (Bison removed in 16.6.0) and extra preprocessor licenses (e.g. NVIDIA) | Include full upstream `LICENSE.txt`; grammar historically GPL-3.0 with Bison exception — review before bundling. |
| `naga` / `naga-c` | naga 30 (`libnaga_c.so`, `linux/naga-c`) | `MIT OR Apache-2.0` | Cargo.toml explicitly declares `MIT OR Apache-2.0`; choose one or comply with both. |
| `CSspv` | `AssetStudio.Utility/CSspv` (BSD-2-Clause per local LICENSE) | `BSD-2-Clause` | © 2017 Matthäus G. Chajdas; preserve copyright/disclaimer if porting. |
| Autodesk FBX SDK | 2020.3.7 (`libAssetStudio.FBXNative.so`, Windows DLLs) | Proprietary (no SPDX) | Not open source; redistribution/platform availability limited; evaluate before shipping. `glTF`/`GLB` is the primary cross-platform model format. Build script also statically links zlib 1.3.1 (`Zlib`) and libxml2 2.12.10 (`MIT`). |
| FMOD Engine | Optional `libfmod.so` / `fmod*.dll` | Proprietary (no SPDX) | User-supplied under FMOD terms; optional audio path. |
| C# NuGet packages in ref | Avalonia 11.3.12, Silk.NET.Vulkan 2.23.0, NVorbis 0.10.5, Fmod5Sharp 3.1.0, Kyaru.Texture2DDecoder 0.17.0, Mono.Cecil 0.11.5, ImageSharp.Drawing, Vortice.D3DCompiler, MessagePack, Newtonsoft.Json, ZstdSharp.Port, System.CommandLine, xUnit | Per-package (not recorded in ref repo) | Not planned runtime dependencies of the C++ rewrite; audit package licenses if any code is ported. |

## 3. Planned C++23 Dependencies

Resolution strategy per `PROGRESS.md`: use system `ZLIB::ZLIB` and `LibLZMA::LibLZMA`; resolve
`googletest`, `spdlog`, `nlohmann_json`, `glm`, `lz4`, `zstd`, `libdeflate`, and `Vulkan-Headers`
via `find_package(... QUIET)` with cached `FetchContent` fallback.

| Dependency | Planned use | SPDX identifier | Version / source notes |
| --- | --- | --- | --- |
| ZLIB | deflate/zlib stream handling | `Zlib` | System `zlib1g-dev` 1.3.1 (`ZLIB::ZLIB`); system copyright lists Zlib. |
| liblzma (XZ Utils) | LZMA blocks and `.tpk` decompression | `0BSD` | System `liblzma-dev` 5.8.3 (`LibLZMA::LibLZMA`); system copyright lists 0BSD for liblzma. |
| lz4 | UnityFS LZ4/LZ4HC blocks | `BSD-2-Clause` | Runtime `liblz4.so.1` 1.10.0; confirm BSD-2-Clause headers when vendoring. |
| zstd | UnityFS Zstd blocks | `BSD-3-Clause OR GPL-2.0-only` | Runtime `libzstd.so.1` 1.5.7; choose `BSD-3-Clause`; note dual license. |
| libdeflate | Fast zlib/deflate and PNG compression path | `MIT` | Runtime `libdeflate.so.0` 1.23; system copyright uses Debian name “Expat” (= MIT). |
| spdlog | Logging (`as_core`) | `MIT` | Upstream LICENSE; note bundled/used `fmt` is also `MIT` (stated in spdlog LICENSE). |
| nlohmann/json | JSON parse/dump, Addressables catalogs, config | `MIT` | Upstream `LICENSE.MIT`. |
| GLM | Math/vector/matrix types | `MIT` | Upstream `copying.txt` offers Happy Bunny License or MIT; select `MIT`. |
| GoogleTest | Unit tests | `BSD-3-Clause` | Upstream LICENSE (© Google Inc.); test-only dependency. |
| Qt 6 Widgets (`qt6-base-dev`) | `as_gui_qt` only | `LGPL-3.0-only OR GPL-3.0-only` (plus commercial option from Qt Company) | Official Qt 6 licensing page: LGPLv3 (or GPLv3) or commercial; some modules are GPLv3-only; Qt tools are GPLv3 with Qt GPL exception 1.0. Dynamically link and ship license/relinking info. Not yet installed on host (`PROGRESS.md`). |
| Vulkan-Headers | `as_renderer_vulkan` only | `Apache-2.0 OR MIT` | Upstream `LICENSE.md`: files fall under Apache-2.0 or MIT (MIT files also Apache-2.0); include notices and Apache-2.0 terms. Renderer runs on system Vulkan loader/lavapipe; macOS uses MoltenVK (verify its license separately before bundling). |

## 4. Compliance and Release Notes

- **Attribution:** MIT/BSD/Zlib/0BSD projects require preserving copyright and license text in
  source and binary distributions; generate a consolidated `THIRD_PARTY_NOTICES.md` in Phase 7.
- **Apache-2.0:** include `LICENSE` and any `NOTICE`, document modifications, and retain patent
  grants (SPIRV-Cross, Vulkan-Headers; naga if chosen under Apache-2.0).
- **LGPL-2.1-or-later (vkd3d):** if distributed, keep it dynamically linked, provide the exact
  corresponding source and local patch, and allow users to relink/replace the library.
- **LGPL-3.0-only (Qt 6):** dynamically link Qt libraries, provide license text and relinking
  instructions; avoid GPL-only modules unless the whole distribution complies with GPLv3.
- **Proprietary components:** Autodesk FBX SDK and FMOD cannot be redistributed freely; do not
  ship their binaries unless terms are satisfied. Prefer glTF/GLB and native/managed-free audio
  paths; treat these as optional adapters.
- **GPL text in glslang:** keep the upstream `LICENSE.txt`; verify whether any GPL-covered grammar
  output is actually included in the bundled `libglslang.so` before release.
- **Test data:** `testdata/` is untracked and `testdata/local/` is gitignored; verify provenance
  and reproduction/distribution rights (UnityDataTools/Unity fixtures under the Unity Companion
  License) before committing or packaging test data.
- **Future candidates** named in `REWRITE_PLAN.md` §3 (libpng, libspng/fpng, libwebp, ASTC
  Encoder, Vulkan Memory Allocator, liburing, FFmpeg, Assimp, etc.) are not adopted yet and
  require license review plus a recorded decision before introduction.
- **Phase 7 gate:** license audit reconciled with pinned dependency versions, full license texts
  and notices packaged, and an SPDX/SBOM manifest produced.
