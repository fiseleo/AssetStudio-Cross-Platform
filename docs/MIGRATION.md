# AssetStudio Native — Migration Audit

> Phase 0 inventory of `../ref-linux-port` (branch `linux-port`, README v2.4.0, assembly
> version 1.36.00, MIT). Source of truth for parity tracking; `REWRITE_PLAN.md` defines the
> target module layout and priorities.

## 1. Feature Inventory (ref-linux-port)

| Area | Capability present in ref-linux-port | C++ target |
| --- | --- | --- |
| Input/containers | Files/folders, drag-drop, UnityFS/UnityRaw/UnityWeb, WebFile (`UnityWebData1.0`), `.splitN` merge, GZip/Brotli/Zip, `ENCR`/`Blk`/`Mhy`/`Blb`/game-specific pre-processing | `as_io`, `as_compression`, `as_unity_bundles` |
| Serialized data | SerializedFile formats v5–v26 (Unity 2.x–6000.7), endianness, large files, externals, ResourceFile `.resS` | `as_unity_serialized`, `as_unity_versions` |
| Type trees | Inline TypeTree, TPK database (`lzma.tpk`, Unity 3.4–6000.7.0a3), TypeTreeDumps InfoJson extension, extracted `.typetreedata` (6000.5+), shared sub-trees (v26), `[SerializeReference]` registries v1/v2/v3 | `as_unity_typetree`, `as_unity_versions` |
| Objects | Texture2D/Sprite/SpriteAtlas/Cubemap/Texture2DArray/Texture3D/CubemapArray, TerrainData, Mesh/Material, Shader, AudioClip, VideoClip/MovieTexture, AnimationClip/Animator, GameObject/Transform/Renderer hierarchy, MonoBehaviour, Font, TextAsset; dump/JSON for any class | `as_unity_objects`, `as_texture`, `as_mesh`, `as_audio`, `as_shader` |
| MonoBehaviours | Type-tree fields, extracted type trees, or assemblies via Mono.Cecil (`--dummy_dlls` / Load assembly folder) | `as_unity_objects` + `as_unity_typetree` (native assembly path TBD) |
| Addressables | `catalog.json` 1.x–4.x, `catalog.bin` v1–v3, catalog bundles/TextAssets, Address column/filter, CLI `--containers`/`AddressablesCatalogs.json` | `as_assets` |
| Shaders | Unity 5.x–6000.7 parsing; D3D9/DXBC/DXIL → SPIR-V (vkd3d) → GLSL (SPIRV-Cross); Vulkan/SMOL-V; WebGPU WGSL; game shader preview (D3D11, Vulkan, GLES3/GLCore, WebGPU) | `as_shader`, `as_renderer_vulkan` |
| Models/export | FBX (native SDK) and glTF 2.0 `.gltf`/`.glb` (no native lib), OBJ mesh export, skins, blend shapes, animations, materials/textures; image export PNG/JPEG/BMP/TGA/WebP; Convert/Raw/Dump/JSON, asset list XML, scene JSON, class structures; YAML/AnimationClip helpers | `as_mesh`, `as_exporter`, `as_texture`, `as_shader` |
| Audio/video | Optional FMOD for WAV export; without FMOD FSB5 via Fmod5Sharp to OGG/WAV; NVorbis decode; preview via PulseAudio/PipeWire; video via GStreamer | `as_audio`, `as_gui_core` |
| GUI | Avalonia app: asset browser, scene hierarchy, asset list, previews, Dump tab, TypeTree viewer, export options, theme, regex filter, Asset Browser, UnityCN dialog; headless test harness | `as_gui_core`, `as_gui_qt`, `as_renderer_core` |
| CLI | `AssetStudio.CLI <input> <output>` with game/type/name/container/export/image/group/unity-version/map/key/AI/dummy-dll/typetree-dumps/model-format/logger options | `as_cli` |
| Runtime/perf | Parallel loading/export, thread-safe readers, `MemoryBudget`, mmap spill storage (`SpillStorage`), verbose logging without formatting | `as_core`, `as_io`, `as_exporter` |
| Crypto/game support | `GameManager` with Normal/UnityCN/GI/SR/ZZZ/BH3/NetEase/OPFP/FairGuard/Mr0k/Mhy/Blk and many per-game transforms; `Keys.json`, AI asset indexes | `as_unity_bundles` (optional crypto), `as_assets` |
| Tests | `AssetStudio.Tests` xUnit (59 tests): shader/Vulkan/GLSL/WGSL, color space, shadows, Addressables, glTF, blend shapes, file formats; synthetic fixtures | `tests/` (GoogleTest) |
| Packaging | `build-linux.sh` (linux-x64 self-contained), `build-packages.sh` (AppImage + `.deb`), Windows CI builds | Phase 7 packaging |

## 2. C# Module → C++ Module Mapping

| C# source area (`../ref-linux-port`) | C++ module/target |
| --- | --- |
| `AssetStudio/FileReader.cs`, `EndianBinaryReader.cs`, `OffsetStream.cs`, `StreamFile.cs` | `src/io` (`as_io`) |
| `AssetStudio/SerializedFile.cs`, `SerializedFileHeader.cs`, `SerializedType.cs`, `ObjectReader.cs`, `ResourceReader.cs`, `LocalSerializedObjectIdentifier.cs`, `FileIdentifier.cs` | `src/unity/serialized` (`as_unity_serialized`) |
| `AssetStudio/BundleFile.cs`, `WebFile.cs`, `AssetsManager.cs` (container/loading parts) | `src/unity/bundles` (`as_unity_bundles`) + `src/assets` |
| `AssetStudio/TypeTree*.cs`, `TypeTreeDatabase.cs`, `TypeTreeHelper.cs`, `Resources/lzma.tpk` | `src/unity/typetree` (`as_unity_typetree`) |
| `AssetStudio/Classes/*.cs`, `ClassIDType.cs`, `GraphicsFormat.cs`, `TypeFlags.cs`, `PlayerSettings.cs` | `src/unity/objects` (`as_unity_objects`), `src/unity/versions` |
| `AssetStudio/GameManager.cs`, `Game.cs`, `Crypto/*`, `UnityCNManager.cs`, `MhyFile.cs`, `BlbFile.cs`, `XORStream.cs`, `SpillStorage.cs`, `MemoryBudget.cs` | `src/unity/bundles`/`src/unity/versions`, `src/core`, `src/io` |
| `AssetStudio/AddressablesCatalog.cs`, `AssetMap.cs`, `ResourceMap.cs`, `ResourceIndex.cs`, `AIVersionManager.cs` | `src/assets` (`as_assets`) |
| `AssetStudio.Utility/Texture2DConverter.cs`, `Texture2DExtensions.cs`, `TextureImageExtensions.cs`, `ImageExtensions.cs`, `SpriteHelper.cs`, `TerrainDataConverter.cs` | `src/texture` (`as_texture`) |
| `AssetStudio.Utility/ModelConverter.cs`, `ModelExporter.cs`, `GltfExporter.cs`, `YAML/AnimationClip*.*` | `src/mesh` (`as_mesh`), `src/exporter` (`as_exporter`) |
| `AssetStudio.FBXWrapper/*`, `AssetStudio.FBXNative/*` | Optional FBX adapter in `as_exporter` (native FBX SDK licensing/platform review; glTF/GLB is primary) |
| `AssetStudio.Utility/ShaderConverter.cs`, `Vkd3dShader.cs`, `SpirVShaderConverter.cs`, `ShaderRendering.cs`, `CSspv/*`, `Smolv/*`, `Vortice.D3DCompiler` use | `src/shader` (`as_shader`) + `src/renderer/*` for preview |
| `AssetStudio.Utility/AudioClipConverter.cs`, `Fsb5Decoder.cs`, `FMOD Studio API/*`, Avalonia `AudioPlayer.cs`, `VideoPlayer.cs` | `src/audio` (`as_audio`), GUI preview |
| `AssetStudio.Utility/AssemblyLoader.cs`, `MyAssemblyResolver.cs`, `Unity.CecilTools/*`, `Unity.SerializationLogic/*`, `MonoBehaviourConverter.cs`, `TypeDefinitionConverter.cs` | `src/unity/objects` / `as_assets` (native replacement for assembly inspection TBD) |
| `AssetStudio/YAML/*`, `AssetStudio.Utility/YAML/*` | `src/unity/typetree` + `src/exporter` |
| `AssetStudio/Logger.cs`, `Progress.cs`, `AppData.cs`, `ImportHelper.cs` | `src/core`, `src/io`, `src/platform` |
| `AssetStudio.CLI/*` (`Program.cs`, `Components/CommandLine.cs`, `Studio.cs`, `Exporter.cs`) | `src/cli` (`as_cli`) |
| `AssetStudio.Avalonia/Views/MainWindow.*`, `Studio.cs`, `Exporter.cs`, `Settings.cs`, `Components/*` | `src/gui/core` (`as_gui_core`) + `src/gui/qt` (`as_gui_qt`) |
| `AssetStudio.Avalonia/VulkanMeshRenderer*.cs`, `MeshRenderer.cs`, `ModelAnimator.cs`, `BlendShapeSet.cs`, `ShaderPreview.cs`, `Shaders/*` | `src/renderer/core` (`as_renderer_core`) + `src/renderer/vulkan` (`as_renderer_vulkan`) |
| `AssetStudio.Avalonia/NativeLibraries.cs`, `AssetStudio.PInvoke/DllLoader.cs` | `src/io` / `src/platform/*` dynamic library loader |
| `AssetStudio.GUI/*` (WinForms) | Dropped; behavior covered by `as_gui_qt` |
| `AssetStudio.Tests/*` and `linux/*`, `build-*-linux.sh`, `build-packages.sh` | `tests/`, `benchmarks/`, `packaging/`, CI |

## 3. Platform-Specific Code & Native/P/Invoke Dependencies

| Component / file | Mechanism found | Platform | C++ plan |
| --- | --- | --- | --- |
| `AssetStudio.PInvoke/DllLoader.cs` | `LoadLibraryEx` (`kernel32.dll`) on Windows; `NativeLibrary.Load` for `lib<name>.so`/`.dylib` on POSIX; `x64`/`x86` subfolder | Win/Linux/macOS | `as_io`/`src/platform` dynamic loader using `LoadLibraryW` / `dlopen`; same arch subfolder convention |
| `AssetStudio.Avalonia/NativeLibraries.cs` | Resolver for FMOD/FBX names (`.dll`/`.so`/`.dylib`), x64/x86/arm64; `DllImportResolver` | Win/Linux/macOS | Unified optional-library resolver; Linux `libfmod.so`, `libAssetStudio.FBXNative.so` |
| `AssetStudio/MemoryBudget.cs` | `GlobalMemoryStatusEx` via `DllImport("kernel32.dll")`; Linux reads `/proc/meminfo` | Win/Linux | `as_core` system-memory probe (`/proc/meminfo`, `GlobalMemoryStatusEx`, macOS API) |
| `AssetStudio/SpillStorage.cs` | Mmap spill files; Linux `XDG_CACHE_HOME`/`~/.cache` + immediate unlink, Windows/macOS temp dir + `DeleteOnClose` | Win/Linux/macOS | `as_io` spill storage abstraction |
| `AssetStudio/ConsoleHelper.cs` | `kernel32.dll` (`AllocConsole`, `SetConsoleTitle`, `GetConsoleWindow`), `user32.dll` (`ShowWindow`) | Windows | Console handling in `src/platform/windows`; portable CLI in `as_cli` |
| `AssetStudio/FontHelper.cs` | `gdi32.dll` `AddFontMemResourceEx` | Windows | Replace with Qt font loading / portable preview path |
| `AssetStudio.Utility/FMOD Studio API/fmod.cs` | P/Invoke to `fmod`/`fmod64`/`version.dll` | Win/Linux (optional) | Optional `libfmod` adapter in `as_audio`; managed FSB5 fallback lacks direct C++ equivalent for now |
| `AssetStudio.Utility/ACL/ACL.cs` | P/Invoke `acl`, `sracl`, `acldb` (Windows DLLs in `AssetStudio.GUI/Libraries/x64|x86`) | Windows | Defer/optional animation-clip codec plugin |
| `AssetStudio.Utility/Vkd3dShader.cs`, `ShaderConverter.cs` | Dynamic load `libvkd3d-shader.so`, `libspirv-cross-c-shared.so`, `libglslang.so`, `libnaga_c.so`; Windows `HLSLDecompiler.dll`/`Vortice.D3DCompiler` | Win (DX) / Linux (Vulkan path) | `as_shader` backend adapters; prefer portable vkd3d/SPIRV-Cross; keep Windows DX decompile optional |
| `AssetStudio.FBXNative` + `build-fbxnative-linux.sh` | Autodesk FBX SDK 2020.3.7; static zlib 1.3.1 + libxml2 2.12.10; `libAssetStudio.FBXNative.so` needs glibc ≥2.28; FBX SDK is not thread-safe (export serialized) | Win/Linux | Optional FBX adapter; evaluate Autodesk license and cross-platform support; glTF/GLB primary |
| `AssetStudio.Avalonia` preview pipeline | `Silk.NET.Vulkan` + `libvulkan.so.1`; software fallback (`ASSETSTUDIO_RENDERER=software`); embedded SPIR-V GLSL shaders built with `glslc` | Linux (plus Windows GUI OpenTK) | `as_renderer_vulkan`; Vulkan-Headers; offscreen/MSAA; software fallback; macOS via MoltenVK |
| Lua/GStreamer/external processes | `libpulse-simple.so.0`, `pw-play`/`paplay`/`ffplay`, GStreamer (`playbin`/`appsink`), `xdg-open`/`open`/`explorer.exe`, `dbus-send` | Linux/desktop | GUI-side adapters in `src/platform`; never required by core/CLI |
| `Kyaru.Texture2DDecoder.Linux/Windows` NuGet | Native texture decoder (DXT/ETC/ASTC/Crunch) | Win/Linux | `as_texture` native decoders (own or reviewed third-party) |
| `build-linux.sh`, `build-packages.sh` | Accepts only `linux-x64`; self-contained .NET publish; AppImage + `.deb`; strips PDB | Linux | Phase 7 native packaging for Linux/Windows/macOS |

## 4. Porting Priority

Priority is a proposed implementation order aligned with `REWRITE_PLAN.md` §13 phases; it does
not remove any ref-linux-port capability from the parity target.

| Priority | Scope | Targets |
| --- | --- | --- |
| **P0** — first usable native milestone | CMake/C++23 foundation; tiered I/O + bounded FD cache + `MemoryBudget` + thread pool; zlib/lzma/lz4/zstd; UnityFS header/blocks/directory + SerializedFile v22/v23/v26; inline TypeTree + TPK + extracted `.typetreedata`; ObjectReader; Asset Database; basic Texture2D/Sprite/Mesh/AudioClip export; raw/JSON/dump; CLI `inspect`/`list`/`export`; bounds/overflow/corruption handling; GoogleTest + synthetic fixtures | `as_core`, `as_io`, `as_compression`, `as_unity_versions`, `as_unity_typetree`, `as_unity_serialized`, `as_unity_objects`, `as_unity_bundles`, `as_assets`, `as_texture` (base), `as_exporter` (base), `as_cli` |
| **P1** — parity and interactive use | Full texture families (Cubemap/Array/3D/CubemapArray, SpriteAtlas, TerrainData), full export set (PNG/JPEG/BMP/TGA/WebP/DDS, glTF/GLB, OBJ, WAV/raw audio, shader dump, YAML/AnimationClip), MonoBehaviour type trees + `SerializeReference` + assembly option, Addressables catalogs, shader conversion (D3D9/DXBC/DXIL/Vulkan/WebGPU), animation/skin/blend-shape data, Qt 6 GUI (`as_gui_core`/`as_gui_qt`), renderer core + Vulkan preview, audio/video preview, WebFile/Brotli/Zip/split files, game crypto/UnityCN/keys, optional FBX backend | `as_texture`, `as_mesh`, `as_audio`, `as_shader`, `as_exporter`, `as_assets`, `as_gui_core`, `as_gui_qt`, `as_renderer_core`, `as_renderer_vulkan` |
| **P2** — long tail / optimization | Advanced renderer (GPU skinning, game shader preview/shadows/sky, pipeline/shader/GPU caches, blend-shape sliders), AssetMap/Asset Browser/AI indexes, per-game decryption variants (`Mhy`/`Blk`/`Mr0k`/NetEase/etc.), ACL/SRA/DBACL animation codecs, GStreamer video, BuildReport/ContentDirectory tooling as needed, SIMD paths, optional io_uring, Windows/macOS backends and packaging, Phase 6 performance tuning | `as_renderer_vulkan`, `as_assets`, `as_unity_bundles`, `as_gui_qt`, `src/platform/*`, packaging/benchmarks |

## 5. Migration Rules

- Reimplement in idiomatic C++23; do not line-by-line translate C# or carry WinForms/Avalonia/UI
  code into core (`REWRITE_PLAN.md` §15).
- Keep `linux-port` C# as the behavioral oracle until parity tests pass; never delete old code
  before new functionality is verified.
- Every ported module gets correctness fixtures from `testdata/` and/or synthetic files, plus
  sanitizer (ASan/UBSan/TSan) runs.
- Update `PROGRESS.md` after each module/phase; record only measured benchmarks in `BENCHMARKS.md`.
