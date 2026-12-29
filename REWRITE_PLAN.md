我會把它寫成可以直接交給 Codex、Claude Code 之類的 AI Coding Agent 執行的重構規格書。你可以存成 `REWRITE_PLAN.md`。

````markdown
# AssetStudio Native — Cross-Platform C++ Rewrite Plan

## 1. 專案目標

將現有 AssetStudio LinuxMod 的 linux-port 分支重構為獨立、原生、高效能的跨平台 Unity 資源瀏覽與匯出工具。

全面採用 C++23，逐步移除 C#、.NET、WinForms、Avalonia 等相依性。

最終支援：

- Linux x86_64 / ARM64
- Windows x86_64
- macOS Apple Silicon / x86_64

Linux 為主要開發平台，所有平台共用同一份核心程式碼。

## 2. 專案來源與上游策略

### 主要功能參考

https://github.com/fiseleo/assetstudio-LinuxMod/tree/linux-port

以此分支的功能作為重構基準，保留既有 Linux 版本的特色與能力。

### Unity 格式更新參考

https://github.com/Razviar/assetstudio

Razviar 僅作為以下用途：

- Unity 新版本檔案格式研究
- SerializedFile 結構更新
- UnityFS 格式更新
- TypeTree 結構更新
- Unity Object 欄位與版本差異
- 資源解析錯誤修正參考

禁止直接將 Razviar 的 Windows 專案架構引入新專案。

不再以持續 merge upstream 為主要維護方式。

所有上游更新應經過分析、重新實作及回歸測試。

其他參考來源：

- https://github.com/Perfare/AssetStudio
- https://github.com/aelurum/AssetStudioMod
- https://github.com/K0lb3/UnityPy

使用第三方程式碼時必須遵守對應授權。

## 3. 技術選型

### 基礎

- Language: C++23
- Build System: CMake
- Build Backend: Ninja
- Dependency Manager: vcpkg manifest
- GUI: Qt 6 Widgets
- Graphics API: Vulkan
- macOS Graphics: MoltenVK
- Shader Intermediate Representation: SPIR-V
- Testing: GoogleTest
- Benchmark: Google Benchmark
- Logging: spdlog
- JSON: nlohmann/json
- Math: GLM

### 候選原生函式庫

- LZ4
- liblzma
- zlib
- Zstandard
- libpng
- libwebp
- ASTC Encoder
- SPIRV-Cross
- vkd3d-shader
- Vulkan Memory Allocator
- FFmpeg
- Assimp

導入前確認實際需求、相容性及授權條件。

禁止為了重構而重新發明成熟的第三方函式庫。

## 4. 架構設計

採用模組化架構，核心程式庫不得依賴 Qt 或特定作業系統的 GUI。

```text
AssetStudio-Native/
├── CMakeLists.txt
├── CMakePresets.json
├── vcpkg.json
├── cmake/
├── src/
│   ├── core/
│   ├── io/
│   ├── compression/
│   ├── serialization/
│   ├── unity/
│   │   ├── bundles/
│   │   ├── serialized/
│   │   ├── typetree/
│   │   ├── objects/
│   │   └── versions/
│   ├── assets/
│   ├── texture/
│   ├── mesh/
│   ├── animation/
│   ├── shader/
│   ├── renderer/
│   │   └── vulkan/
│   ├── audio/
│   ├── video/
│   ├── exporter/
│   ├── platform/
│   │   ├── linux/
│   │   ├── windows/
│   │   └── macos/
│   ├── gui/
│   └── cli/
├── shaders/
├── resources/
├── tests/
├── benchmarks/
├── third_party/
├── packaging/
└── docs/
```

GUI 與 CLI 共用核心 API。

Renderer 可獨立停用，無 GPU 的環境仍可執行解析與匯出。

各模組應有獨立 CMake target，避免循環依賴。

## 5. 核心設計原則

### 5.1 記憶體管理

- RAII
- std::unique_ptr
- std::span
- std::string_view
- std::pmr
- Memory-mapped files
- Lazy loading
- Bounded LRU cache

避免不必要的資料複製及大量小型記憶體配置。

禁止預設將所有 AssetBundle 解壓至 RAM。

壓縮資料依格式特性採用分塊解壓、串流解壓或暫存檔。

所有非擁有型 view 必須具有明確的生命週期。

### 5.2 大型資源管理

建立 Asset Database，優先索引：

- Asset ID
- PathID
- ClassID
- Name
- Container
- File Offset
- Serialized Size
- Dependencies
- Unity Version

完整物件資料由預覽或匯出需求觸發載入。

支援：

- 非同步索引
- 增量載入
- 分頁查詢
- 可取消任務
- 快取容量限制
- 選用持久化索引

長期設計目標為瀏覽超過 100 GB 的資源集合，同時維持可控的記憶體使用量。

此目標必須透過實測驗證。

### 5.3 多執行緒

建立共用 Thread Pool 與 Task Scheduler。

工作類型：

- File IO
- Bundle decompression
- Asset parsing
- Texture decoding
- Mesh processing
- Asset exporting

要求：

- 限制同時執行數量
- 支援工作取消
- 支援進度回報
- 避免無限制建立執行緒
- 避免背景工作阻塞 GUI
- 依照記憶體預算限制大型工作

### 5.4 SIMD

針對具有實測瓶頸的模組提供：

- SSE4.2
- AVX2
- ARM NEON
- Scalar fallback

透過 runtime CPU feature detection 選擇實作。

所有 SIMD 路徑必須具有正確性測試。

## 6. Unity 解析核心

以 linux-port 現有功能建立相容性清單。

主要支援：

- UnityFS
- UnityRaw
- UnityWeb
- SerializedFile
- TypeTree
- ResourceFile
- WebGL Data
- Split Files

優先涵蓋 Unity 5.x 至 Unity 6.x，並逐步補齊既有舊版本相容性。

### 物件類型

- Texture2D
- Texture2DArray
- Sprite
- SpriteAtlas
- Mesh
- Material
- Shader
- GameObject
- Transform
- MeshRenderer
- SkinnedMeshRenderer
- Animator
- AnimationClip
- Avatar
- AudioClip
- VideoClip
- TextAsset
- MonoBehaviour
- Font

Unity 版本差異集中管理，避免版本判斷散落於 GUI 和 Exporter。

支援未知物件的 Raw Data 與 TypeTree Dump。

## 7. Vulkan Renderer

以現有 linux-port Vulkan renderer 的功能為基準重新實作。

### 基本功能

- Mesh Preview
- Model Preview
- Texture Preview
- Material Preview
- Wireframe
- Normal Visualization
- UV Visualization
- Orbit Camera
- MSAA
- Offscreen Rendering

### 進階功能

- GPU Skinning
- Skeleton Visualization
- Animation Playback
- Blend Shapes
- Material Parameters
- Game Shader Preview
- Shader Cache
- Pipeline Cache
- GPU Resource Cache

### Shader Pipeline

研究並保留現有流程：

```text
Unity Shader
    ├── DXBC → vkd3d-shader → SPIR-V
    ├── SPIR-V → Vulkan
    └── SPIR-V → SPIRV-Cross → GLSL
```

對無法轉換或缺少執行環境的 Shader 提供內建材質 fallback。

不得保證所有遊戲 Shader 都能完整還原。

macOS 透過 MoltenVK 執行，必須檢查裝置功能及擴充支援。

## 8. GUI

使用 Qt 6 Widgets 建立統一跨平台介面。

主要介面：

- Scene Hierarchy
- Asset List
- Asset Browser
- Preview
- Inspector
- TypeTree Viewer
- Dump Viewer
- Export Manager
- Task Manager
- Settings
- Log Viewer

使用 Qt Model/View 架構。

大型清單使用 QAbstractItemModel，避免為每筆資源建立獨立 Widget。

支援：

- Dark / Light Theme
- HiDPI
- Drag and Drop
- 多語言
- Regex Search
- Type Filtering
- Container Filtering
- PathID Search
- 多選批次匯出
- 非同步預覽

不得依賴 WinForms 或 Windows 專屬 UI API。

## 9. 匯出功能

圖片：

- PNG
- JPEG
- BMP
- TGA
- WebP
- DDS

模型：

- OBJ
- glTF 2.0
- GLB
- FBX

其他：

- JSON
- Raw Binary
- Text
- WAV
- 原始音訊
- 原始影片
- Shader Dump

優先實作 glTF 2.0 / GLB 作為跨平台模型匯出格式。

FBX 必須評估第三方 SDK 的平台支援與授權限制。

保留原有匯出選項，包括透明通道、Normal Map、Sprite 還原、檔名格式與重複檔案處理。

## 10. CLI

提供獨立原生 CLI。

預期使用方式：

```bash
assetstudio inspect ./assets
assetstudio list ./assets
assetstudio export ./assets --type Texture2D
assetstudio export ./assets --type Mesh --format glb
assetstudio export ./assets --output ./export
assetstudio benchmark ./assets
```

CLI 不得依賴 GUI 初始化。

支援 JSON 輸出、進度回報、錯誤碼及批次處理。

## 11. 安全性與穩定性

所有輸入檔案視為不可信資料。

必須實作：

- Bounds checking
- Integer overflow checking
- Allocation limits
- Decompression limits
- Recursion depth limits
- Export path validation
- Invalid offset validation
- Graceful error handling

使用 std::expected 或等效錯誤傳遞機制。

單一損壞的 Asset 不應導致整批工作中止。

提供 ASan、UBSan、TSan 測試組態。

## 12. 效能驗證

以現有 linux-port 作為比較基準。

測量：

- 冷啟動時間
- Bundle 載入時間
- 首次顯示資源清單時間
- Peak RSS
- CPU 使用率
- Texture 解碼吞吐量
- Mesh 匯出吞吐量
- 大量匯出耗時
- GPU VRAM 使用量
- GUI 回應延遲

測試不同規模的合法測試資料集。

禁止在沒有 benchmark 的情況下宣稱效能提升。

正確性優先於速度。

## 13. 開發階段

### Phase 0 — Audit

- 分析 linux-port 完整原始碼
- 建立現有功能清單
- 建立第三方相依性清單
- 分析平台限定程式碼
- 建立效能基準
- 建立格式相容性測試資料
- 撰寫 MIGRATION.md

### Phase 1 — Foundation

- CMake
- C++23
- 跨平台 CI
- Logging
- File IO
- Binary Reader
- Endianness
- Memory Mapping
- Thread Pool
- Unit Tests

### Phase 2 — Unity Core

- Bundle Reader
- Compression
- SerializedFile
- TypeTree
- Object Reader
- Asset Database
- CLI Inspector

### Phase 3 — Asset Processing

- Texture
- Sprite
- Mesh
- Material
- Audio
- 基礎匯出
- 正確性對照測試

### Phase 4 — GUI

- Qt 6 主視窗
- Asset List
- Scene Hierarchy
- 搜尋與篩選
- Inspector
- 非同步工作管理

### Phase 5 — Renderer

- Vulkan 初始化
- Texture Preview
- Mesh Preview
- Material Preview
- Model Preview
- Animation
- Game Shader Preview

### Phase 6 — Feature Parity

- 補齊 linux-port 既有功能
- 完整匯出功能
- 版本相容性
- 大型資料集最佳化
- 記憶體最佳化

### Phase 7 — Distribution

- Linux AppImage
- Linux DEB
- Windows ZIP / Installer
- macOS App Bundle / DMG
- CI 自動建置
- 授權文件
- 使用者文件

## 14. Git 分支策略

```text
main             原有上游基準
linux-port       現有 C# 功能參考版本
native-rewrite   C++ 主開發分支
```

重構期間保留 linux-port。

不得在新版本通過功能驗證前刪除舊版實作。

新版本成熟後，再評估將 native-rewrite 設為預設分支。

## 15. AI Coding Agent 執行規則

1. 開始前完整閱讀本文件。
2. 先分析現有程式碼，再進行實作。
3. 不得直接逐行翻譯 C# 為 C++。
4. 使用符合現代 C++ 的架構重新設計。
5. 不得一次重寫所有模組。
6. 每個階段必須可以獨立建置與測試。
7. 每次完成模組都要更新進度文件。
8. 不得以空函式或假資料冒充完成。
9. 不得為了通過測試而移除既有功能。
10. 不得引入不必要的相依性。
11. 不得假設 Linux 專屬 API 能在其他平台使用。
12. 不得使用未驗證的效能數據。
13. 保留既有授權與著作權聲明。
14. 未經授權不得刪除舊分支或強制推送。
15. 完成一個階段後，在沒有阻礙時繼續下一階段。

維護以下文件：

- ARCHITECTURE.md
- MIGRATION.md
- ROADMAP.md
- PROGRESS.md
- COMPATIBILITY.md
- BENCHMARKS.md
- UPSTREAM_CHANGES.md
- THIRD_PARTY_LICENSES.md

## 16. 第一次執行任務

從 Phase 0 開始。

首先分析 linux-port 分支的完整專案結構、功能、原生函式庫與平台相依性。

產出實際的移植清單及架構文件。

完成後建立 C++23、CMake、Ninja 的基礎工程，實作 Binary Reader、File IO 與第一組單元測試。

第一個可執行里程碑：

原生 C++ CLI 能夠開啟 UnityFS AssetBundle，
正確讀取 Header、Block Information、Directory Information，
並列出內部檔案資訊。

此里程碑不依賴 Qt、Vulkan 或 .NET。
````

我刻意把 **Unity 格式解析核心放在 GUI 和 Vulkan 前面**，避免 AI 一開始就花大量時間做漂亮的空殼介面。

這份是重構規格草案，尚未逐檔審查整個 `linux-port`，所以也要求 AI 第一階段先做實際原始碼盤點，再決定哪些現有原生程式碼可以直接沿用。
-# 📒 記進小本本：不行決定以 C++23 重構 AssetStudio，Razviar 僅作格式更