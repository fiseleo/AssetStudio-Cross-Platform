# AssetStudio Native — Format Compatibility

> Audit of `../ref-linux-port` (branch `linux-port`, 2026-09) compatibility claims, grounded in
> `CURRENT_STATE.md`, `UNITY_6000_FIXES.md`, `README.md`, and reader source. Target coverage is
> **Unity 2.x through Unity 6000.7**, with SerializedFile versions up to 26.

## 1. SerializedFile Format Matrix

| Format | Unity range / name in `SerializedFileFormatVersion.cs` | Notable layout features handled |
| --- | --- | --- |
| 5 | 1.2.0–2.0.0 (`Unknown_5`) | oldest recognized format; legacy header path |
| 6 | 2.1.0–2.6.1 (`Unknown_6`) | legacy header path |
| 7 | 3.0.0b (`Unknown_7`) | metadata starts including Unity version string |
| 8 | 3.0.0–3.4.2 (`Unknown_8`) | target platform field |
| 9 | 3.5.0–4.7.2 (`Unknown_9`) | endianness byte + reserved in header |
| 10–14 | Unity 5.0.0 alphas (`HasScriptTypeIndex`=11, `HasTypeTreeHashes`=13, `Unknown_14`) | script type index, type-tree hashes; pre-14 uses 32-bit PathIDs |
| 15 | 5.0.1–5.4.0 (`SupportsStrippedObject`) | stripped-object flag; byteStart is 32-bit pre-22 |
| 16 | 5.5.0a (`RefactoredClassId`) | type IDs reference `m_Types`; 64-bit aligned PathIDs from 14 |
| 17 | 5.5.0unk–2018.4 (`RefactorTypeData`) | refactored type data |
| 18 | 2019.1a (`RefactorShareableTypeTreeData`) | shareable type tree data |
| 19 | 2019.1unk (`TypeTreeNodeWithTypeFlags`) | type flags on nodes |
| 20 | 2019.2 (`SupportsRefObject`) | reference objects |
| 21 | 2019.3–2019.4 (`StoresTypeDependencies`) | script type dependencies |
| 22 | 2020.1–2023.x / 6000.x (`LargeFilesSupport`) | 64-bit metadata/file size/data offset; 64-bit byteStart |
| 23 | 6000.5 (`TypeTreeBlobs`) | per-type 16-byte type tree hash + size-prefixed `mhtt` blob; size 0 means extracted to `.typetreedata` |
| 24–25 | `Unknown_24`, `Unknown_25` | reserved/unknown in ref |
| 26 | 6000.7 (`SharedTypeTrees`) | `mhtt` blob ends with sub-tree hashes; type flag `0x20` nodes reference shared sub-trees stored in a table after reference types |

Header behavior in `SerializedFile.cs`: version ≥7 reads null-terminated Unity version and
`buildType`; ≥8 reads target platform; ≥13 reads enable-type-tree flag; ≥22 re-reads metadata/file
size/data offset as 64-bit. Format-22 files are used across 2020.1–6000.x; 6000.5+ files may be
format 23 and 6000.7 files format 26.

## 2. Containers, Wrappers, and Split Files

| Format / wrapper | Support in ref-linux-port |
| --- | --- |
| `UnityFS` | Main modern archive: header (signature/version/unityVersion/unityRevision/size/compressed+uncompressed block-info sizes/flags), blocks info + directory, storage blocks, nodes; archive versions handled through v9 (`StorageBlock.Offset` exercised by `testdata/LeadingEdgeBuilds/AssetBundlesLz4`) |
| `UnityRaw`, `UnityWeb` | Supported; version 6 is routed through the `UnityFS` path; `UnityWeb` payload decompressed |
| `UnityArchive` | Signature recognized in `BundleFile.cs` but parser is `//TODO` (not implemented in ref) |
| `UnityWebData1.0` (`WebFile`) | WebGL data archive: header paths/offsets/lengths, extracted files; `.data.br` (Brotli) and `.data.gz` (GZip) handled through outer wrappers |
| `UnityWeb`/WebGL data samples | `testdata/WebBundles/HelloWorld.data`, `.data.br`, `.data.gz`, plus non-bundle negative sample |
| Split files | `.splitN` entries merged before loading in `AssetsManager`; `ResourceFile` (`*.resS`, `*.resource`) resolved relative to owning assets file |
| Outer wrappers / containers | GZip, Brotli, Zip, `ENCR`, `Blk`, `Mhy`, `Blb`, game-specific pre-processing (`FileReader.PreProcessing`), block files |
| Compression types | `None`, `Lzma`, `Lz4`, `Lz4HC`, `Lzham`, `Lz4Mr0k`/`Lz4Inv`, `Zstd`, `Lz4Lit4`/`Lz4Lit5` enum entries; archive flags include combined/padding/old-web/UnityCN encryption |

## 3. TypeTree, TPK, Extracted Type Trees, SerializeReference

- **Inline TypeTree:** per-SerializedFile node tree with version/level/flags/type/name/byte-size/index/meta-flag; shared-subtree expansion for format 26.
- **TPK database (`lzma.tpk`, ~200 KB):** compressed TPK (`TPK*` magic, release root nodes) made from AssetRipper TypeTreeDumps and the UnityPy database, covering Unity **3.4 to 6000.7.0a3**; used for files built without type trees. Extensible via TypeTreeDumps `InfoJson/<version>.json` files in the configured dumps folder; MonoBehaviour is excluded (script-dependent) and versions newer than the DB fall back to the latest known layouts with a warning.
- **Extracted type trees (6000.5+ `.typetreedata`):** UnityFS archive containing one `mhtt` blob per entry, named by the lowercase hex of the SerializedType's type-tree hash (reference types included); loaded when supplied with the files or found next to them, otherwise the file's types have empty trees and a warning is logged.
- **`[SerializeReference]` registries (MonoBehaviour):** version 1 (2019.3–2021.1) with `int id` fields and repeated `ReferencedObject 00000000` nodes; version 2 (2021.2–6000.6) as a `ManagedReferencesRegistry references` node at the end of the type tree; version 3 (6000.7, format 26) as a frame `{int version; int size; ReferencedManagedType types[]; {SInt64 rid; int type; int dataSize} objects[]; data}` before the first script field (type flag `0x10`).

## 4. Object / Asset Compatibility Matrix

| Area | Supported in ref-linux-port | Version notes / verification |
| --- | --- | --- |
| Textures | Texture2D, Sprite, SpriteAtlas; Cubemap (horizontal cross); Texture2DArray/Texture3D (folder, image per slice); CubemapArray (cross per cube); GraphicsFormat (2019.1+) mapped to decoder TextureFormat; TerrainData heightmap (16-bit PNG + Unity RAW + JSON) | Cubemap/Texture3D verified with real samples; Texture2DArray/CubemapArray slice layout only verified with synthetic files; 2023.2 removed `m_ForcedFallbackFormat`/`m_DownscaleFallback`; texture layout changes table in `UNITY_6000_FIXES.md` (5.4/5.5/5.6/2019.1/2020.2/2023.2) |
| Sprites / atlases | Sprite, SpriteAtlas, sprite image extraction; channels toggle & zoom in GUI | 6000.5.0a3 `m_IsPolygon` removed; 6000.5.0a7 `SpriteRenderData.m_BlendShapes`; 6000.6.0a3 atlas fields changed (sprites matched by render-data key) |
| Meshes / models | Mesh, model hierarchy, sub-meshes, materials/textures, skins, blend shapes/morph targets, animations; export FBX and glTF 2.0 `.gltf`/`.glb` (no native lib), OBJ mesh export; glTF validated with Khronos glTF-Validator | glTF in-between blend shapes become separate targets (`name@weight`); Standard/URP/HDRP Lit metallic/roughness/occlusion/emission mapping; 6000.2 mesh LOD fields + 6000.6.0a5 `m_MeshUsageFlags` replacement |
| Audio | AudioClip (Unity 5+ FSB5), pre-5 FMOD sound types; WAV export via optional FMOD, otherwise Fmod5Sharp FSB5 decode (Vorbis → `.ogg`, PCM/ADPCM → `.wav`); preview via PulseAudio/PipeWire or external player; NVorbis decode | Formats: PCM, Vorbis, ADPCM, MP3, PSMVAG, HEVAG, XMA, AAC, GCADPCM, ATRAC9; preview codecs WAV/Ogg Vorbis |
| Shaders | Unity 5.x–6000.7 parsing; `m_PlayerSubPrograms` (2021.3.10+/2022.1.13+); parameter blobs; DirectX (D3D9/DXBC SM4/5/DXIL) → SPIR-V via vkd3d-shader → GLSL via SPIRV-Cross; Vulkan SPIR-V programs (SMOL-V 0/1); WebGPU WGSL; game shader preview for D3D11/Vulkan/GLES3/GLCore/WebGPU | 2023.1.0a9 removed `SerializedPass.m_EditorDataHash`/`m_Platforms`; platform 28 = D3D12 (6000.7) exported like D3D11 (GPU types 34/37 seen); Switch2 (27) like consoles but no real sample seen; Metal/console/GLSL ES 1.0 programs unsupported in game preview |
| Class layout changes | `ObjectReader.IsVersionAtLeast` compares full version incl. release stage; layout table: 2023.2.0a13/2023.3.0a16/6000.2/6000.3/6000.4/6000.5/6000.6/6000.7 fixes for Renderer, AnimatorController, Sprite, AnimationClip, SpriteAtlas, Mesh, Shader | See `UNITY_6000_FIXES.md` table; verified against AssetRipper TypeTreeDumps and UnityDataTools samples |
| MonoBehaviour | Fields from file/extracted type tree or compiled assemblies (`--dummy_dlls`, Load assembly folder); `[SerializeReference]` v1/v2/v3 | Assembly path uses Mono.Cecil in C#; type tree fallback supported |
| Any class | `Dump`/JSON of type-tree fields for arbitrary classes; CLI `--types` accepts any class; MonoBehaviour without converter uses raw/JSON fallback | Files without type trees rely on TPK DB or assemblies |
| Addressables | `catalog.json` (1.x–4.x, from first 2019 format) and `catalog.bin` (binary v1–v3); loaded with bundles, next to them (up to two folders above), or as catalog TextAssets; Address column/info/filter in GUI; CLI `--containers` matches addresses and writes `AddressablesCatalogs.json` | Binary catalogs verified against Unity Addressables 1.21.x/2.11.2/4.0.1 serializers |
| Video | VideoClip/MovieTexture export of original data / `.ogv`; Avalonia playback via GStreamer (`playbin`/`appsink`) or external player | Requires GStreamer for in-process playback; tested with generated mp4/webm/ogv |

**Known gaps (from `CURRENT_STATE.md`):** extracted `.typetreedata` only auto-discovered when loaded
with files or in the same folder; D3D12 program type numbers not public; Texture array slice layout
assumes slices sequential with mips; TPK ends at 6000.7.0a3; game-shader preview lacks Metal/console/
GLSL ES 1.0 and refuses structured-buffer programs; video preview needs GStreamer; WinForms GUI
compile-only on Linux; Addressables JSON 1.19+ tested via older format logic.

## 5. `./testdata` Inventory

Local untracked corpus (179 files, 26,418,415 bytes ≈ 25.2 MiB); `testdata/local/` is gitignored.
Counts include manifests/README/AGENTS metadata files.

| Folder | Files | Size | Contents / compatibility coverage |
| --- | ---: | ---: | --- |
| `AddressableBuildLayouts/` | 2 | 164 KiB | Addressables `buildlayout_2025.01.28.*.json` |
| `AssetBundles/` | 12 | 11,584 KiB | UnityDataTools bundles for `2019.4.0f1`, `2020.3.0f1`, `2021.3.0f1`, `2022.1.20f1`, `2023.1.0a16` (`assetbundle`, `scenes`) + AGENTS/CLAUDE |
| `AssetBundleTypeTreeVariations/` | 23 | 184 KiB | v22 (6000.0.65f1), v23 inline and extracted (6000.6.0a1, `.typetreedata`), v26 shared sub-trees (6000.7.0b2), no-type-tree bundles, mono/prefab serialized files, manifests |
| `BuildReports/` | 4 | 1,640 KiB | Reference `AssetBundle`, `Player`, `happyHarvest` `.buildreport` + README |
| `ContentLayoutVersions/` | 2 | 28 KiB | `ContentLayout.json` v2/v3 |
| `contentdirectory-zstd/` | 2 | 16 KiB | `BuildManifestHash.txt`, zstd content archive `content0.archive` |
| `ExtractedTypeTree/` | 2 | 12 KiB | Serialized file + sidecar `.typetreedata` |
| `LeadingEdgeBuilds/` | 79 | 2,168 KiB | `AssetBundles` (LZMA) and `AssetBundlesLz4` (chunked, archive v9 block offsets), `ContentDirectory` (`.cf`, `.resource`, `.resS`), BuildReport samples |
| `LegacyFormats/` | 10 | 1,764 KiB | Unity-version legacy samples: `v6format.unity`, `v8format.mat`, `v9format.prefab`, `v14format.asset`, `v17format.unity`, `v22_strippedVersion`, `v26format.assets`, CAB + bundles (`alienprefab`, `v22.scene.bundle`) |
| `PlayerData/` | 4 | 180 KiB | Player build `2022.1.20f1`: `level0`, `level0.resS` + docs |
| `PlayerDataCompressed/` | 2 | 460 KiB | Unity Archive `data.unity3d` (Unity 2021.3.20f1, built without TypeTrees) + README |
| `PlayerNoTypeTree/` | 5 | 28 KiB | `level0`/`level1`/`sharedassets0.assets`/`sharedassets1.assets` without type trees |
| `PlayerWithTypeTrees/` | 10 | 840 KiB | Unity 6000.0.65f1 player (format 22): globalgamemanagers*, level0/1, sharedassets0/1 (+ `.resS`), `LastBuild.buildreport` |
| `PlayerWithTypeTreesV26/` | 10 | 956 KiB | Unity 6000.7.0b2 player (format 26): same project as above plus `resources.assets`, `LastBuild.buildreport` |
| `WebBundles/` | 4 | 3,948 KiB | `HelloWorld.data`, `.data.br`, `.data.gz`, `NotAWebBundle.txt` |
| `local/` | 5 | 2,372 KiB | Real-world bundles for local validation (gitignored; **paths/names intentionally omitted**) |
| Top-level files | 3 | — | `invalidfile` (negative case), `TextFile.txt`, `YamlFormat.asset` |

Additional format-test coverage in the ref suite (no files in `./testdata`): asset lists/AssetMaps,
UnityCN keys, synthetic SerializedFiles from TypeTreeDumps, TypeTreeDumps InfoJson fixtures,
`catalog_v1/v2/v3.bin` and `vulkan_entry_2021.3.bin` in `AssetStudio.Tests/Fixtures`, plus
UnityDataTools synthetic/real samples referenced in `CURRENT_STATE.md`.
