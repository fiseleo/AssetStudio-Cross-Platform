# Upstream Changes and Compatibility References

Tracking source: `../ref-linux-port` branch `linux-port` (state dated 2026-09-27, based on
AssetStudio v2.4.x). Primary references are
[`CURRENT_STATE.md`](../ref-linux-port/CURRENT_STATE.md) and
[`UNITY_6000_FIXES.md`](../ref-linux-port/UNITY_6000_FIXES.md); the consolidated format matrix for
this native rewrite is in [`COMPATIBILITY.md`](COMPATIBILITY.md). Keep those references updated when
a new Unity version or file format is supported.

## 1. Support Baseline

- Unity asset coverage: Unity 2.x through Unity 6000.7.
- `SerializedFile` formats: through 22 (2020.1–2023.x / 6000.x), 23 (6000.5 type tree blobs),
  and 26 (6000.7 shared sub trees).
- Type tree database (`lzma.tpk`, ~200 KB): Unity 3.4 through 6000.7.0a3, built from
  AssetRipper/TypeTreeDumps and UnityPy data. Newer versions without type trees fall back to the
  latest known layouts and log a warning; newer `InfoJson/<version>.json` files can extend it.
- Extracted type trees (6000.5+): `.typetreedata` UnityFS archives with one `mhtt` blob per entry,
  named by the lowercase hex of the SerializedType type-tree hash. Auto-loaded when given with the
  files or placed beside them; otherwise a warning is emitted.

## 2. SerializedFile Format Timeline

| Format | Unity range | Reference / tracking point |
| --- | --- | --- |
| 5–14 | 1.2.0–Unity 5 alpha | Legacy headers; script type index, hashes, 32-bit PathIDs before 14 |
| 15–19 | 5.0.1–2019.1 | Stripped objects, refactored type data, shareable type trees, type flags |
| 20–21 | 2019.2–2019.4 | Reference objects, script type dependencies |
| 22 | 2020.1–2023.x / 6000.x | 64-bit metadata/file/data offsets and `byteStart` (`LargeFilesSupport`) |
| 23 | 6000.5 | Per-type 16-byte hash + size-prefixed `mhtt` type tree blob; size 0 means extracted to `.typetreedata` |
| 24–25 | Unknown / reserved | `Unknown_24`, `Unknown_25` in `SerializedFileFormatVersion.cs` |
| 26 | 6000.7 | `mhtt` blob ends with sub-tree hashes; type flag `0x20` nodes reference a shared sub-tree table after reference types |

Version-dependent header handling in `SerializedFile.cs`: version ≥7 reads the Unity version and
build type; ≥8 reads target platform; ≥13 reads the enable-type-tree flag; ≥22 re-reads metadata
size, file size, and data offset as 64-bit. Release-stage-aware comparison
(`ObjectReader.IsVersionAtLeast`) is required because several layouts changed mid-alpha.

## 3. Unity 6000 Shader and Class Layout Fixes

The original `UNITY_6000_FIXES.md` bug report covered 1,082 shader parse failures and 21,989+
type-tree string-length errors (`0x68637261` = "arch" misread as a string length) caused by
reading fields removed from `SerializedPass`. The initial fix excluded Unity 6000 with
`version[0] < 6000`; later bisection against release type trees placed the removal at
**2023.1.0a9**. Tracking references:

| Since | Class | Upstream change to track |
| --- | --- | --- |
| 2023.1.0a9 | Shader | `SerializedPass.m_EditorDataHash`, `m_Platforms` (and pre-2021.2 keyword masks) removed |
| 2023.2.0a13 | Renderer | `m_RayTracingAccelStructBuildFlagsOverride`, `m_RayTracingAccelStructBuildFlags` |
| 2023.3.0a16 (6000.0) | Renderer | `m_SmallMeshCulling` |
| 6000.2.0a8 | Renderer / Mesh | `m_ForceMeshLod`, `m_MeshLodSelectionBias`; Mesh `m_MeshLodInfo` at end |
| 6000.2.0b2 | AnimatorController | `ValueArray.m_EntityIdValues` |
| 6000.3.0a5 | Renderer | `m_MaskInteraction` |
| 6000.4.0a2 | AnimatorController | `m_EvaluateTransitionsOnStart` |
| 6000.5.0a3 | Sprite | `m_IsPolygon` removed |
| 6000.5.0a7 | Sprite / AnimationClip | `SpriteRenderData.m_BlendShapes`; `GenericBinding.metaData` |
| 6000.6.0a2 | Shader | Parameter indices become `Binding` structs (8 bytes) |
| 6000.6.0a3 | SpriteAtlas | `m_PackedSprites` / `m_PackedSpriteNamesToIndex` removed; `SpriteAtlasData.spriteInstanceData` added; match sprites by render-data key |
| 6000.6.0a5 | Mesh | `m_MeshUsageFlags` replaced by `m_PreBake*CollisionMesh` fields |
| 6000.6.0a7 | Shader | `BufferBinding.m_ResourceType` |
| 6000.7.0a2 | Shader | `ProgramParameters.m_SpecializationConstantParams` replaces vector/matrix parameters |
| 6000.7.0a3 | Shader | `SerializedPass.m_SerializedDynamicBranchKeywordMask` |

Shader program tracking:

- `SerializedProgram.m_PlayerSubPrograms`, `m_ParameterBlobIndices`, and `Shader.stageCounts` exist
  from 2021.3.10+/2022.1.13+ onward (including 2023 and Unity 6); older version checks that only
  listed 2021/2022 must not be reused.
- Player builds from 2021.3.10+/2022.1.13+/Unity 6 store programs in `m_PlayerSubPrograms`;
  the compressed blob also contains parameter entries referenced by `m_ParameterBlobIndices`,
  which must be skipped rather than parsed as programs.
- Shader platform 28 = D3D12 (6000.7); GPU program types are not public (34 = vertex, 37 = pixel
  observed), programs are DXBC containers (DXIL or SM4/5), exported like D3D11. WebGPU (26) and
  Switch2 (27) programs remain gaps/edge cases.

## 4. Texture and Managed Reference Layout References

From `UNITY_6000_FIXES.md` (validated with TypeTreeDumps and synthetic files at each change):

| Class | Layout tracking |
| --- | --- |
| Cubemap | Texture2D then `m_SourceTextures` (4.0+); six faces sequentially, stored top-down |
| Texture3D | 4.0 fields; 5.2 `m_MipCount`; 5.4 `m_IsReadable`; 5.6 `m_StreamData` |
| Texture2DArray | 5.4 fields; 5.6 `m_StreamData`; 2023.2 `m_MipsStripped`, `m_IgnoreMipmapLimit`, `m_MipmapLimitGroupName` |
| CubemapArray | 5.5 fields; 5.6 `m_StreamData` |
| Cubemap/3D/Array | 2019.1 `m_ColorSpace`/`m_Format` move to front and use GraphicsFormat; 2020.2 `m_UsageMode` |
| SpriteAtlas | 6000.6.0a3 field changes; atlas sprite matching by render-data key |
| Texture2D | 2023.2 removed `m_ForcedFallbackFormat`, `m_DownscaleFallback` |

`[SerializeReference]` registries (MonoBehaviour):

- v1 (2019.3–2021.1): `int id` fields and repeated `ReferencedObject 00000000` nodes.
- v2 (2021.2–6000.6): `ManagedReferencesRegistry references` node at end of type tree.
- v3 (6000.7 / format 26): frame `{int version; int size; ReferencedManagedType types[];
  {SInt64 rid; int type; int dataSize} objects[]; data}` before the first script field
  (type flag `0x10`).

## 5. Known Gaps to Recheck Upstream

- Extracted `.typetreedata` discovery only works by load order/same folder; no recursive search.
- D3D12 GPU program type numbers are not public; Switch2 (27) had no real sample.
- Texture2DArray/CubemapArray slice layout is synthetic-verified only; Texture3D/Cubemap verified
  with real WebGPU samples.
- Type tree database stops at 6000.7.0a3; newer versions need `InfoJson` updates.
- Game shader preview lacks Metal/console/GLSL ES 1.0, rejects structured-buffer programs, and
  does not use real reflection probes/skyboxes.
- Video preview requires GStreamer; Addressables JSON 1.19+ only exercised through older format
  logic; WinForms GUI previews compile-only on Linux.
- Upstream test suite: 59 xUnit tests covering shaders/parameters, Vulkan/GLSL/WGSL programs,
  color space, shadows, Addressables, AssetMaps, glTF, blend shapes, and file formats.

## 6. Verification Sources and Update Checklist

Upstream verification used:

- **AssetRipper/TypeTreeDumps** `InfoJson/<version>.json` for bisecting exact alpha/beta layout
  changes, plus TypeTreeDumps `InfoJson` fixtures for newer-version support.
- **UnityDataTools `TestCommon/Data`** real samples: players and bundles from 2019.4 to 6000.7,
  including `AssetBundleTypeTreeVariations` (v22/v23 inline+extracted/v26).
- Synthetic `SerializedFile` (format 22) files generated from release type trees for classes
  without public samples; differential checks between manual readers and type-tree reads.
- Public demo bundles and real Windows bundles from Decentraland (6000.0/6000.2, validated with
  Khronos glTF-Validator), plus Khronos validation layers for shader paths.

For each future Unity update:

1. Check `CURRENT_STATE.md` and `UNITY_6000_FIXES.md` in `ref-linux-port` for new layout notes,
   then update this file and `COMPATIBILITY.md`.
2. Bisect changed classes against TypeTreeDumps release type trees and add/adjust version checks
   using full-version, release-stage-aware comparisons.
3. Add or refresh fixtures under `testdata/` (players/bundles with type trees, no-type-tree files,
   extracted `.typetreedata`, and class-specific synthetic files where needed).
4. Re-verify TypeTree database coverage, extracted type-tree discovery, and serialized-file format
   dispatch (formats 22/23/26 first).
5. Re-run format, exporter, shader, and renderer tests and record any new known gaps or upstream
   bug-fix references here.

## Razviar/assetstudio Upstream Diff

- Checked `../ref-razviar/UNITY_6000_FIXES.md`, core readers (`BundleFile.cs`, `SerializedFile.cs`,
  `SerializedFileFormatVersion.cs`, `TypeTreeHelper.cs`, `ObjectReader.cs`, `BuildTarget.cs`,
  `ClassIDType.cs`, `CommonString.cs`), the listed `Classes/*` and `AssetStudio.Utility/*`
  converters against `src/unity/`, `src/texture/`, `src/mesh/`, `src/shader/`, `src/audio/` and
  the inline sprite/atlas/video readers in `src/exporter/PipelineExporter.cpp`.
- Counts: **27 findings** - **11 Must**, **9 Nice**, **7 Skip**.
- Major gaps confirmed: TextureFormat 66-82 numbering/signed decode and Switch texture
  deswizzling (`m_PlatformBlob`), format 23-26 extracted/shared type trees, CompressedMesh,
  shader player subprogram/parameter blobs, SpriteRenderData and SpriteAtlas secondary-texture
  parsing, 6000.6 `cah:/` resource names, and 2019.4 format-6 bundle header padding.
- Already covered: CommonString/ClassID tables, blocks-info-at-end and exact LZMA/LZ4/Zstd size
  checks, format-9 block offsets, SerializedFile header/object/script ordering, Mesh channel/
  streamed conversions, VideoClip/AudioClip 5+/AssetBundle/MonoBehaviour layouts, and the
  §3/§4 tracked class layout changes via the TypeTree path. Razviar has no dedicated
  Cubemap/Texture3D/CubemapArray readers (checked against `ref-linux-port`).

| ID | Category & Files (ref-razviar vs src/) | Unity Version / Format | Diff & Fix Summary | Priority |
| --- | --- | --- | --- | --- |
| R1 | Bundle / `../ref-razviar/AssetStudio/BundleFile.cs` vs `src/unity/bundles/BundleReader.cpp` | UnityFS format 6 (2019.4+) | Some 2019.4 builds pad the format-6 header to 16 bytes; Razviar skips it only when all padding bytes are zero and flags != 0x40. Our reader starts blocks info immediately after the header, so those bundles fail or desync. | Must |
| R2 | SerializedFile / `../ref-razviar/AssetStudio/SerializedFile.cs` (`ReadTypeTreeInfo`) and `TypeTree.cs` vs `src/unity/typetree/TypeTree.cpp`, `src/unity/serialized/SerializedFile.cpp` | formats 23-25 (6000.5-6000.7a) | Razviar reads the trailing shared-sub-tree hash list for 23-25 when the record size fits exactly one list, tolerates `tthm`/`mhtt` mismatch with a warning, and resyncs to the record size. Our `TypeTree::parse` never reads 23-25 references and hard-fails on trailing bytes or non-`mhtt` magic. | Must |
| R3 | TypeTree / `../ref-razviar/AssetStudio/SerializedFile.cs` (`SpliceSubTrees`) vs `src/unity/typetree/TypeTree.cpp` | format 26 (6000.7.0b2+) | Razviar's `0x20` shared-node splice replaces the placeholder's own children, copies subtree-root flags and caps nesting at 64. Our `expand` keeps stale placeholder children, keeps placeholder flags, and throws on missing/cyclic subtrees, aborting the whole SerializedFile instead of dropping one broken tree with a warning. | Must |
| R4 | SerializedFile / `../ref-razviar/AssetStudio/SerializedFile.cs` (`ResolveTypeTrees`) vs `src/unity/serialized/SerializedFile.cpp` | formats 23-26 (6000.5+) | Razviar resolves extracted trees and size-0 shared sub-trees after load from loaded files or a hash-named sidecar (case-insensitive) and warns per missing tree. Ours probes only adjacent `.typetreedata`/`AssetBundle.typetreedata` with lowercase keys; a size-0 shared record calls `blob(0)` and fails, and a missing subtree aborts parse (extends §5 gap). | Must |
| R5 | SerializedFile / `../ref-razviar/AssetStudio/SerializedFile.cs` (`TryParseVersion`) vs `src/unity/serialized/SerializedFile.cpp`, `src/unity/versions/UnityVersion.cpp` | all / formats >26 | An unparseable or stripped Unity version silently becomes 0.0.0 here; Razviar warns, marks the file stripped and lets an external version override supply it. We also accept formats 27-32 silently instead of warning and reading them as 26. | Nice |
| R6 | Texture / `../ref-razviar/AssetStudio/Classes/Texture2D.cs` vs `src/texture/TextureTypes.hpp`, `src/texture/TextureDecoder.cpp` | Unity 2019.1+ formats 66-82 | Unity values 66-74 (ASTC_HDR_4x4..RGBA64) are shifted up by `R16_Alt` here and signed formats 75-82 (R8_SIGNED..RGBA64_SIGNED) are missing, so ASTC-HDR/RG32/RGB48/RGBA64 decode wrong or throw. Port Unity numbering and signed `s + 128` decode; keep the legacy 66=R16 remap only for old fork/miHoYo files. | Must |
| R7 | Texture / `../ref-razviar/AssetStudio/Classes/Texture2D.cs`, `AssetStudio.Utility/Texture2DConverter.cs`, `Texture2DSwitchDeswizzler.cs` vs `src/unity/objects/CoreObjects.cpp`, `src/texture/TextureDecoder.cpp` | 2020.2+ / Switch (BuildTarget 19) | Our Texture2D reader discards `m_PlatformBlob` and blindly skips its length with no bounds rewind or warning; no Switch block-linear unswizzle or RGB24/BGR24-as-RGBA32/BGRA32 remap exists. Add blob retention, gobs-per-block deswizzle, padded-size/crop validation and platform gating. | Must |
| R8 | Sprite / `../ref-razviar/AssetStudio/Classes/Sprite.cs` vs `src/unity/objects/CoreObjects.cpp`, `src/exporter/PipelineExporter.cpp` | 2017+ / 6000.5 | Our Sprite reader stops after `m_RD.texture`; `alphaTexture`, `secondaryTextures`, submeshes/VertexData, `textureRect`/`textureRectOffset`/`atlasRectOffset`, `settingsRaw`, `downscaleMultiplier` and 6000.5 `m_BlendShapes` are not parsed. Extraction relies on a best-effort TypeTree scan for `textureRect` and otherwise crops with `Sprite.m_Rect`. | Must |
| R9 | Sprite/SpriteAtlas / `../ref-razviar/AssetStudio/Classes/Sprite.cs`, `SpriteAtlas.cs` vs `src/exporter/PipelineExporter.cpp` (sprite path) | 2020.2+ / 6000.6.0a3+ | `SecondarySpriteTexture.name` is read as a null-terminated string instead of an aligned string (Razviar #29), misaligning later atlas entries. In 6000.6 multi-entry atlases any non-matching entry fails at the unsupported `spriteInstanceData` skip, so later sprites cannot resolve. | Must |
| R10 | Resources / `../ref-razviar/AssetStudio/ResourceReader.cs`, `AssetStudio.Utility/RawExport.cs` vs `src/unity/assets/AssetDatabase.cpp` | Unity 6000.6+ `cah:/` paths | Our `resolve_source` requires an extension-terminated leaf and rejects bare names, so 6000.6 `cah:/` names without extension fail. Implement per-class candidate order (`.resource` then `.resS` for AudioClip/VideoClip, reverse for others, then bare name) in sibling and bundle lookup. | Must |
| R11 | Mesh / `../ref-razviar/AssetStudio/Classes/Mesh.cs` vs `src/unity/objects/CoreObjects.cpp`, `src/mesh/MeshDecoder.cpp` | 2.6+/5.0+ `m_MeshCompression != 0` | Only inline or streamed `m_VertexData` is decoded; `m_CompressedMesh` packed vertices, UVs, normals, tangents, weights, bind poses, triangles and colors are never read or unpacked. Compressed meshes export empty or fail with an invalid vertex data error. | Must |
| R12 | Shader / `../ref-razviar/AssetStudio/Classes/Shader.cs`, `AssetStudio.Utility/ShaderConverter.cs` vs `src/shader/ShaderInspector.cpp` | 2021.3.10+/2022.1.13+ (Unity 6); 2019.3+ multi-segment | Our inspector reads an entry table from every decompressed segment instead of segment 0 and loses platform/tier grouping; it parses every blob entry as a program instead of selecting `m_PlayerSubPrograms.m_BlobIndex` and skipping parameter entries (`m_ParameterBlobIndices`). `passes()` also reports only `m_SubPrograms`, and no common-parameter merge/parameter listing (#22/#23) is produced. | Must |
| R13 | Texture / `../ref-razviar/AssetStudio/Classes/Texture2DArray.cs` vs `src/unity/objects/CoreObjects.cpp` | 2023.2 / 2023.3 (6000.0) | Razviar gates Texture2DArray `m_IgnoreMipmapLimit`/`m_MipmapLimitGroupName` at 2023.3 (6000.0); our no-TypeTree fallback uses 2023.2, misreading 2023.2 arrays without trees. Razviar also falls back to the TypeTree when the version read does not end at object end; ours only checks field names. | Nice |
| R14 | Texture / `../ref-razviar/AssetStudio/Classes/Texture2D.cs`, `Texture.cs` vs `src/unity/objects/CoreObjects.cpp` | 2020.2+/2022.2+; custom/alpha trees | Our Texture2D layout gates `m_MipmapLimitGroupName` and `m_PlatformBlob` only by version, while Razviar checks the actual TypeTree field first. Alpha/custom trees lacking those fields desync; `m_LightmapFormat` normal-map flag is also discarded. | Nice |
| R15 | Texture / `../ref-razviar/AssetStudio.Utility/Texture2DConverter.cs` vs `src/texture/TextureDecoder.cpp` | all | Missing codecs: YUY2, DXT3, PVRTC 2/4bpp, ATC_RGB4/ATC_RGBA8, EAC_R/RG/RG_SIGNED, Crunch variants (DXT1Crunched, DXT5Crunched, ETC_RGB4Crunched, ETC2_RGBA8Crunched) and Xbox360 16-bit byte swap. These throw unsupported or fall through instead of decoding. | Nice |
| R16 | Sprite / `../ref-razviar/AssetStudio.Utility/SpriteHelper.cs` vs `src/texture/SpriteExtractor.cpp`, `src/exporter/PipelineExporter.cpp` | all / 6000.5+ | Razviar clamps negative rect origins to 0 with warning/null, applies packing rotation/flip, tight/diced mesh cutout, split-alpha mask, downscale, keepSize placement and atlas fallback to own render data. Our crop rejects negatives/out-of-bounds and cuts only an axis-aligned rect. | Nice |
| R17 | Texture / `../ref-razviar/AssetStudio/Classes/` (no Cubemap/CubemapArray/Texture3D files) + `../ref-linux-port/AssetStudio/Classes/Cubemap.cs`, `CubemapArray.cs`, `Texture3D.cs` vs `src/unity/objects/CoreObjects.cpp`, `src/exporter/PipelineExporter.cpp` | 4.0+/5.4+/5.5+ | Razviar has no dedicated Cubemap/Texture3D/CubemapArray readers; against `ref-linux-port`, our Cubemap skips trailing `m_SourceTextures` and CubemapArray is not dispatched or exported (class 188 falls back to NamedObject). | Nice |
| R18 | Audio / `../ref-razviar/AssetStudio/Classes/AudioClip.cs`, `AssetStudio.Utility/AudioClipConverter.cs` vs `src/audio/AudioDecoder.cpp`, `src/unity/objects/CoreObjects.cpp` | all / pre-5 | WAV output writes 8-bit PCM unshifted (WAV needs signed-to-unsigned XOR 0x80) and writes float samples as float even when clip bitsPerSample != 32; Razviar converts to 16-bit PCM and clamps. Pre-5 AudioClip parsing stores `m_Type` in the format field and skips `m_Format`, so legacy PCM/type checks can misclassify. | Nice |
| R19 | TypeTree / `../ref-razviar/AssetStudio/TypeTreeHelper.cs` vs `src/unity/typetree/TypeTree.cpp` | all | A class node named `string` whose first child is not Array is read as an aligned string here; Razviar reads it as a class unless its only field is `string`. Dump/field read errors abort the whole object instead of nulling the field, warning and stopping only remaining fields. | Nice |
| R20 | MonoBehaviour/TypeTree / `../ref-razviar/AssetStudio/TypeTreeHelper.cs` vs `src/unity/typetree/TypeTree.cpp` | SerializeReference v1 (2019.3-2021.1) | Version-1 `ManagedReferencesRegistry` output lacks Razviar's synthetic `rid = index` on each repeated entry and still includes the Terminus record in `RefIds`. V2/v3 output (including the v26 fixture) already matches. | Nice |
| R21 | Bundle / `../ref-razviar/AssetStudio/BundleFile.cs` vs `src/unity/bundles/BundleReader.cpp`, `src/compression/Compression.cpp` | formats 6-9 | Blocks-info-at-end uses bundle end (`start + size`), format-9 relative block offsets/alignment, exact LZ4/LZMA/Zstd output-size checks and legacy UnityWeb/UnityRaw v6 routing already match Razviar; only format-6 2019.4 header padding (R1) is missing. | Skip |
| R22 | SerializedFile / `../ref-razviar/AssetStudio/SerializedFile.cs`, `SerializedFileFormatVersion.cs` vs `src/unity/serialized/SerializedFile.cpp`, `src/unity/typetree/TypeTree.cpp` | formats 5-26 | Header v7/v8/v13/v22 branches, object/script/external/ref-type ordering, 64-bit PathIDs/offsets, per-tree `mhtt` hash+size records, format 24/25 registry-first and format 26 shared-table ordering already match; v1/v2/v3 registries parse (v26 fixture exports 21/21). Remaining diffs are R2-R5. | Skip |
| R23 | ObjectReader / BuildTarget / ClassID / CommonString / `../ref-razviar/AssetStudio/ObjectReader.cs`, `BuildTarget.cs`, `ClassIDType.cs`, `CommonString.cs` vs `src/unity/objects/ObjectBase.cpp`, `ClassIDs.inc`, `src/unity/typetree/CommonStrings.inc` | all | ObjectReader bounds/version access and release-stage-aware comparisons are equivalent; CommonString and ClassID tables match (only the `NavMeshProjectSettings = 126` alias is omitted). BuildTarget values are not decoded, which is why Switch/Xbox texture paths are absent (R7/R15). | Skip |
| R24 | Mesh / `../ref-razviar/AssetStudio/Classes/Mesh.cs` vs `src/mesh/MeshDecoder.cpp`, `src/unity/objects/CoreObjects.cpp` | 2017-6000.6 | 2017/2018/2019 vertex-channel format remaps, 32-bit index handling, SubMesh baseVertex stride, streamed `m_DataSize` fallback offsets and the 2022.1/6000.6 two-word tail skip already match Razviar; only CompressedMesh (R11) is missing. | Skip |
| R25 | Classes / TypeTree-driven layouts: `../ref-razviar/AssetStudio/Classes/{Renderer,AnimationClip,AnimatorController,Mesh,Shader,Sprite,SpriteAtlas,Texture2DArray}.cs` vs `src/unity/typetree/TypeTree.cpp`, `src/unity/objects/CoreObjects.cpp` | 2023.1-6000.7 | Layout changes already tracked in §3/§4 (Renderer 2023.2/2023.3/6000.2/6000.3, AnimationClip streamed counts/SerializeReference/metaData/7000 DiscreteCurves, AnimatorController 6000.2/6000.4, Shader 6000.6 Binding/6000.7 specialization+dynamic mask, Mesh 6000.6, Sprite/SpriteAtlas 6000.5/6000.6) are read generically by TypeTree; manual sprite/atlas extraction gaps are split out in R8/R9. | Skip |
| R26 | VideoClip / `../ref-razviar/AssetStudio/Classes/VideoClip.cs` vs `src/exporter/PipelineExporter.cpp` (video parser) | 2017.2+/2020.1+ | Field layout (original path, dimensions/aspect, frame rate/count, audio arrays, 2020 shader PPtrs, streamed resource, split alpha/sRGB) matches Razviar; only the bare `cah:/` resource lookup gap (R10) applies. | Skip |
| R27 | Classes / `../ref-razviar/AssetStudio/Classes/AudioClip.cs`, `AssetBundle.cs`, `MonoBehaviour.cs` vs `src/unity/objects/CoreObjects.cpp` | all | Unity 5+ AudioClip 12-byte flag/alignment block, stream resource and offset/size, AssetBundle preload/container layout, and Behaviour+MonoBehaviour header/fields match; legacy pre-5 audio field mapping and WAV conversion are covered in R18. | Skip |

### Adoption Summary

- **Adopted (13)** — implemented in modern C++23 with synthetic regression tests (`./scripts/verify.sh --release`: **227/227 CTest passed**):
  - **R1**: UnityFS format-6 2019.4+ zero-filled header-to-16-byte padding skip (`BundleReader.cpp`).
  - **R2**: SerializedFile formats 23–25 trailing sub-tree hash list parsing, `tthm` warning tolerance, and blob-size resync (`TypeTree.cpp`, `SerializedFile.cpp`).
  - **R3**: Format-26 `0x20` shared-subtree splice replaces stale placeholder children, copies subtree-root flags, caps nesting at 64 with cycle detection, and drops only a single broken tree on parse (`TypeTree.cpp`, `SerializedFile.cpp`).
  - **R4**: Formats 23–26 size-0 shared/per-type extracted tree resolution via `.typetreedata` or upper/lower-case hash-named sidecar files without aborting parse (`SerializedFile.cpp`).
  - **R5**: Warn on unparseable/`0.0.0` Unity version strings and formats 27–32 (read as format 26) (`SerializedFile.cpp`).
  - **R6**: Fixed `TextureFormat` 66–74 numbering (removed `R16_Alt`) and added signed formats 75–82 (`R8_SIGNED`..`RGBA64_SIGNED`) decode and `GraphicsFormat` mappings (`TextureTypes.hpp`, `TextureDecoder.cpp`).
  - **R7**: Retained `Texture2D.m_PlatformBlob` + `target_platform` with bounds rewind/warn and ported Switch (`BuildTarget::Switch == 38`) block-linear deswizzling with overflow/bounds guards (`CoreObjects.{hpp,cpp}`, `TextureDecoder.cpp`).
  - **R8**: Extended `Sprite` parsing (`m_RenderDataKey`, `alphaTexture`, `secondaryTextures`, `textureRect`, `settingsRaw`, `downscaleMultiplier`, 6000.5 `m_BlendShapes`) with graceful fallback for minimal sprites (`CoreObjects.{hpp,cpp}`, `SpriteLayout.hpp`, `PipelineExporter.cpp`).
  - **R9**: Fixed `SecondarySpriteTexture.name` aligned-string read (Razviar #29) and Unity `6000.6.0a3+` `spriteInstanceData` skip so multi-entry atlases resolve every sprite (`CoreObjects.cpp`, `SpriteLayout.hpp`, `PipelineExporter.cpp`).
  - **R10**: Unity `6000.6+` `cah:/` bare resource lookup with class-specific extension candidate order (`.resource`/`.resS`/bare) while retaining symlink/path traversal protections (`AssetDatabase.cpp`).
  - **R11**: `Mesh.m_CompressedMesh` (`PackedFloatVector`, `PackedIntVector`, `PackedQuatVector`) parsing and budget-checked attribute decoding (`CoreObjects.{hpp,cpp}`, `MeshDecoder.cpp`).
  - **R12**: Shader 2019.3+ multi-segment entry-table parsing (segment 0 only) and 2021.3.10+/Unity 6 `m_PlayerSubPrograms` + `m_ParameterBlobIndices` filtering (`CoreObjects.{hpp,cpp}`, `ShaderLayout.hpp`, `ShaderInspector.cpp`).
  - **R18**: FSB5 `Codec::PCM8` signed-to-unsigned WAV conversion (`byte ^ 0x80`) and pre-5 `AudioClip` `m_Format`/`m_Type` field ordering (`AudioDecoder.cpp`, `CoreObjects.cpp`).
- **Deferred (7)**: `R13–R17, R19–R20` (rarer legacy/custom-tree/codec/sprite-cutout/TypeTree fallback refinements; tracked above for future rounds if real fixtures require them).
- **Skipped (7 + Windows/Crypto)**: `R21–R27` (already covered or matching in this C++23 codebase), plus all Windows/WinForms UI, project structure, and game-specific proprietary encryption/hacks (`Crypto/`, `BlbFile.cs`, `MhyFile.cs`, `UnityCNManager.cs`, `XORStream.cs`, `GameManager.cs`, `Keys.json`) per `REWRITE_PLAN.md` §2.
