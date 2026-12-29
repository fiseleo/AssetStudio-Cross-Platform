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
