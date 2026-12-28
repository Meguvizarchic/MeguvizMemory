# MeguvizMemory 工程状态

当前源码版本：**`1.2.2`**（C ABI `1.1`，`SOVERSION 1`），公开仓库为 [Meguvizarchic/MeguvizMemory](https://github.com/Meguvizarchic/MeguvizMemory)。

许可协议：主协议为 [AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict)](LICENSE)（`LicenseRef-AGPLNC-3.0-Strict`），可选双协议为 [Apache 2.0-NC License](LICENSE-APACHENC)（`LicenseRef-Apache-2.0-NC`），组合 SPDX 表达式为 `LicenseRef-AGPLNC-3.0-Strict OR LicenseRef-Apache-2.0-NC`，第三方与归属声明见 [NOTICE](NOTICE)。

> 本文件是当前工程交付面与资格边界的唯一顶层账本；早期按日追加的历史任务与阶段快照已随仓库治理收束，完整历史记录保存在 Git 提交历史中。

## 当前已交付能力面

- **核心 C / C++17 库（`MeguvizMemory::mgmem`）**：零外部生产依赖（仅 C++17 + `Threads`），默认 `System` 域与有界 `Arena` 域、显式软预算（含 `0` 与动态降预算）、多读互斥写借用（`lease`）、非阻塞 `begin_close` 与显式 `collect`/`drain`/`destroy` 关闭状态机、C++17 RAII 封装（`create_system`/`create_arena`、`with_allocation`、`with_read`/`with_write`）。
- **外部内存导入与隔离（ABI `1.1` + 可选扩展）**：支持 `System` 域标准导入及可选 `checked` 外部释放（`MGMEM_CAP_CHECKED_EXTERNAL_RELEASE`）与 `Arena` 域外部导入（`MGMEM_CAP_ARENA_EXTERNAL_IMPORT`）；强制 `runtime_origin` 路由与运行库级地址重叠/`external_id` 唯一性校验，违约或不确定释放结果触发粘性隔离（poison/quarantine）。
- **原生压力控制器（`MeguvizMemory::pressure`）**：v1 同步通知与 v2 有界队列同域预算仲裁，通知与提交线程不执行同步 `trim`/释放。
- **Android 托管域与 JNI 绑定（`io.github.jichuo1.meguviz:mgmem-android:1.2.2`）**：纯 Java/Kotlin `ManagedMemoryDomain`、`NativeMemoryLease`（含 `copyTo` 1 MiB 直传与作用域受限零拷贝 `withDirectBuffer`）、`MemoryPressureAdapter` 与 `ManagedPressureBackend`；AAR 含 Prefab 模块（`mgmem-android::mgmem`、`mgmem-android::mgmem_pressure_jni`），覆盖 `arm64-v8a`/`armeabi-v7a`/`x86_64`（`minSdk 27`），独立发布于 `meguviz-bom:1.2.0` 之外；另支持独立 NDK SDK 可选目标 `MeguvizMemory::android_jni`。
- **按需独立跨库适配器**：`adapters/compute`、`adapters/compute_host`、`adapters/media`、`adapters/compute_ahb`、`adapters/compute_gpu_ahb`、`adapters/gpu_ahb_gles`（含可选 guarded target）及纯 Java 11 `adapters/packed` 均独立构建，不污染核心依赖图。
- **离线接入评估工具链**：`tools/draft_inventory.py`、`tools/run_adoption.py`、`tools/shadow_estimate.py`、`tools/snapshot_feedback.py` 配合 `ALLOCATION_SITES.json` 与 `ALLOCATION_POLICY.json`，仅产出静态分类、影子记账与策略漂移检查，不自动切换运行时路径。

## 已验证范围与未取得资格边界

所有资格严格按**功能验证 / 机制观察 / 产品性能 / 正式发布**独立判定，不以宿主测试、交叉编译或静态门禁代替真机与发布资格：

| 维度 | 当前已验证范围 | 明确未取得资格（禁止虚报） |
|---|---|---|
| **核心与宿主消费** | Linux/Windows 7-Job 并发 CI 覆盖核心安全与 ABI 1.0/1.1 兼容、Windows `/W4 /WX` 与静态库+基准、Linux ASan/UBSan/LSan + 独立双模 Fuzz 烟测、TSan 并发竞态回归（含 Android JNI 分片句柄表）、Clang C++20/23 与 5 公开头全矩阵（`-fno-exceptions -fno-rtti` + OOM + 毒宏）、C/C++ 与 Java 托管宿主消费及离线合同回归。 | 宿主验证不构成 Android ART、真机稳定性或跨平台性能保证。 |
| **Android ABI 与 16 KiB** | 三 ABI（`arm64-v8a`/`armeabi-v7a`/`x86_64`）NDK 交叉构建、ELF 静态 `PT_LOAD >= 16 KiB`、最小 `DT_NEEDED`、`.dynsym`（23 Core / 43 JNI）与去符号等价校验，及 CI `android-ndk-and-aar` 静态构建与 Gradle AAR（`minCompileSdk=27`）组装门禁；历史上在 API 33 `arm64-v8a`（4 KiB 页）跑过限定短诊断。 | **真实 16 KiB 页加载器运行**、**MTE / HWASan 标记进程与故障试验**、**`armeabi-v7a` 真机覆盖**、**API 34 真机长稳**均未取得资格。 |
| **新版托管域真机与长稳** | 含 `withDirectBuffer`（已覆盖 borrow/managed/stability 三套探针）、Prefab 与压力关闭修复的最新实现已通过宿主 JVM/JNI 及离线构建器合同检查。 | 新版托管域与通用 AAR 尚未完成 **ART / R8 真机与长稳验证**（此前 900 s 托管长稳受设备冻结环境中断为 `INCOMPLETE`，修复后尚未重跑设备）。 |
| **性能、资源与能耗** | 宿主/限定配对测量用于定位热点与回归守门，公开保留正向与反向样本。 | **正式产品性能资格**（历史 DEX A1/A3 `INCONCLUSIVE`，v2 formal 未完整且区间已撤销）、**同完成量进程 RSS/PSS 净收益**与**能耗测量**均未取得资格。 |
| **正式发布与 Maven Central** | 工程候选构建器与本地暂存发布链（AAR/POM/sources/javadoc，含可复现归档、`META-INF` 许可闭包、无头内存 PGP 签名支路与 Central Portal `bundleCentralPublication` 打包校验）已具备离线与静态门禁。 | **正式 Release 未就绪**；Maven Central 尚缺本机 GPG 签名、Central Portal 命名空间验证与上传后 `verify-central` 核对。 |
| **生态与业务接入** | Compute/Media/AHB/GLES 桥（69 项宿主 CTest + `installed_consumer` + CMake Config 正负测）与 `packed` 已通过本地前缀或零污染 CI Mock-SDK 合同测试（`CI_MOCK_SDK_CONTRACT_ONLY`）及 Android NDK 交叉编译。 | **BIL 生产接入维持未接入决定**；Compute/Media/AHB/GLES 桥无真机 GPU/性能资格；**Lumen、系统 `Bitmap` 与 HWUI 未接入**。 |
| **架构与策略边界** | 默认策略恒为 `System/dense`；回退仅停新准入，存量域自然排空。 | **TLB / PMU / PFN 机制研究暂停（`NOT_SELECTED`）**；通用逃逸 `ByteBuffer`、Rust 绑定、slab、Tile Heap、特殊 placement/page_hint 及全局 `malloc`/`new` 替换均未选择。 |

## 公开契约与维护入口

- **总览与 AI 接入技能**：[README.md](README.md) · [MeguvizMemory Skill](.agents/skills/meguviz-memory/SKILL.md)
- **核心架构与 C/C++ 契约**：[ADR-001 所有权与 ABI](docs/ADR-001-ownership-and-abi.md) · [原生接入与图像示例](docs/INTEGRATION.md) · [外部内存导入](docs/EXTERNAL_IMPORT.md) · [C++ 常用调用](docs/CPP_CONVENIENCE.md) · [C++ Checked 导入](docs/CPP_CHECKED_IMPORT.md)
- **Android 与压力契约**：[Android 快速接入](docs/ANDROID_QUICKSTART.md) · [Android 打包说明](bindings/android/README.md) · [托管域关闭顺序](docs/ANDROID_MANAGED_DOMAIN.md) · [托管域同域压力](docs/ANDROID_MANAGED_PRESSURE_CONTRACT.md) · [原生压力适配](docs/ANDROID_PRESSURE.md) · [Java 原生借用](docs/ANDROID_NATIVE_BORROW.md)
- **候选构建器与评估指南**：[Android 候选构建器](docs/ANDROID_CANDIDATE_BUILDER.md) · [宿主候选构建器](docs/HOST_CANDIDATE_BUILDER.md) · [Linux 宿主候选 CI](docs/LINUX_HOST_CANDIDATE_CI.md) · [自动化接入评估](docs/AUTOMATED_ADOPTION.md) · [选择与测量内存路径](docs/PERFORMANCE_PATHS.md) · [配对测量方法](docs/BASELINE_PROTOCOL.md)
- **家族与跨库适配器**：[家族内存合同](docs/FAMILY_MEMORY_CONTRACTS.md) · [Lumen 合同边界](docs/LUMEN_MEMORY_CONTRACTS.md) · [Compute 读桥](adapters/compute/README.md) · [Compute Host 桥](adapters/compute_host/README.md) · [Media 桥](adapters/media/README.md) · [AHB 读桥](adapters/compute_ahb/README.md) · [GPU AHB 桥](adapters/compute_gpu_ahb/README.md) · [GLES AHB 上传](adapters/gpu_ahb_gles/README.md) · [Packed Reader](adapters/packed/README.md)
- **历史只读归档与冻结锁**：[历史基准与反驳基线](docs/BENCHMARK_RESULTS.md) · [BIL 候选去重基线](docs/BIL_CPU_CANDIDATES_00572940.md) · 根目录 [`SOURCE_LOCK.json`](SOURCE_LOCK.json) 为早期冻结归档快照（锚定历史提交 `5f35d923...`，仅用于 `tools/verify_dex_import.py` 与 `tools/verify_dex_arena_import.py` 核验 65 项外部 `DexMeguviz` 源码记录；现行候选构建一律通过 `tools/source_lock.py` 为目标提交重新生成锁文件）。
