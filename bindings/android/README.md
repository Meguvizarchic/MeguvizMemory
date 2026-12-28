# 构建 Android AAR 和本地 Maven 仓库

此 Gradle 工程将候选 ZIP 中的原生库、仓库中的 Java 源码和公共头文件组装为 `mgmem-android`。成品可供应用直接引用，也可通过本地或团队 Maven 仓库分发。已经拿到 AAR 的应用开发者可以从 [Android 快速接入](../../docs/ANDROID_QUICKSTART.md) 开始。

## 准备输入

使用 JDK `17`、Android SDK `37.2`、Build Tools `37.0.0` 和本目录的 Gradle Wrapper。将 SDK 路径配置在本机 `local.properties` 或环境变量中。原生库来自候选 ZIP，Java 源码与 Prefab 头文件来自当前检出；请确保使用**同一次源码构建**的输入，以免 Java 类引用 JNI 中不存在的方法。[从源码生成候选 ZIP](../../docs/ANDROID_CANDIDATE_BUILDER.md)

## 组装 AAR

在 `bindings/android` 目录下运行以下命令。将 `MeguvizMemory-Android-Candidate.zip` 替换为实际文件名，并将算出的摘要与候选提供方记录的值核对；合并用的中间文件会生成在仓库根目录已忽略的 `build/android-universal/MeguvizMemory-universal.aar`（不修改 `dist/`）：

Linux / macOS（`sh`）：

```sh
candidate="$(realpath ../../dist/MeguvizMemory-Android-Candidate.zip)"
digest="$(sha256sum "$candidate" | awk '{print $1}')"
./gradlew :mgmem-android:assembleRelease "-Pmgmem.candidateZip=$candidate" "-Pmgmem.candidateSha256=$digest"
```

Windows（PowerShell）：

```powershell
$candidate = (Resolve-Path '../../dist/MeguvizMemory-Android-Candidate.zip').Path
$digest = (Get-FileHash -Algorithm SHA256 -LiteralPath $candidate).Hash.ToLowerInvariant()
.\gradlew.bat :mgmem-android:assembleRelease "-Pmgmem.candidateZip=$candidate" "-Pmgmem.candidateSha256=$digest"
```

最终产物位于 `mgmem-android/build/outputs/aar/mgmem-android-release.aar`，内含 Java 类、consumer R8 规则、`aarMetadata`（显式声明 `minCompileSdk=27`）、三个 ABI（`arm64-v8a`、`armeabi-v7a`、`x86_64`）的 `libmgmem.so` 与 `libmgmem_pressure_jni.so`、4 份 `META-INF` 许可/声明文件，以及供 CMake 使用的 Prefab 模块。Gradle 只从候选包提取共享库，组装期间不会重新编译原生代码。

## 分发到本地仓库与 Central Portal 打包

沿用上面的候选路径与摘要变量执行本地暂存发布（及可选的 Central Portal bundle 打包）：

Linux / macOS（`sh`）：

```sh
./gradlew :mgmem-android:publishCentralPublicationToCentralStagingRepository :mgmem-android:bundleCentralPublication \
  "-Pmgmem.candidateZip=$candidate" "-Pmgmem.candidateSha256=$digest"
```

Windows（PowerShell）：

```powershell
.\gradlew.bat :mgmem-android:publishCentralPublicationToCentralStagingRepository :mgmem-android:bundleCentralPublication "-Pmgmem.candidateZip=$candidate" "-Pmgmem.candidateSha256=$digest"
```

默认本地仓库输出在 **MeguvizMemory 仓库根目录**的 `build/central-staging/`，可用 `-PcentralStagingDir=<路径>` 指定其他位置。制品坐标为 `io.github.jichuo1.meguviz:mgmem-android:1.2.2`，版本号由 [gradle.properties](gradle.properties) 决定并与根 `CMakeLists.txt` 校验一致（该制品不包含在 `meguviz-bom:1.2.0` 内）。除 AAR 外，目录内还包含 POM（含 `<scm><tag>`）、Gradle 模块元数据、源码包与 Javadoc 包（源码包与 Javadoc 包均内置 `META-INF/{LICENSE,LICENSE-APACHENC,NOTICE}`，全部归档启用可复现时间戳与顺序）。`:mgmem-android:bundleCentralPublication` 会在 `mgmem-android/build/central-bundle/mgmem-android-1.2.2-central-bundle.zip` 生成剔除 `maven-metadata.*` 的 Central Portal 上传包并校验 25 项（未签名）或 30 项（已签名）制品与校验和闭包。

应用可在 `settings.gradle.kts` 的现有仓库配置中加入以下代码，并在运行 Gradle 时通过 `-PmgmemRepo=<本地仓库绝对路径>` 指定包含 `io/` 的仓库根目录：

```kotlin
dependencyResolutionManagement {
    repositories {
        providers.gradleProperty("mgmemRepo").orNull?.let { repo ->
            maven {
                url = uri(repo)
                content { includeGroup("io.github.jichuo1.meguviz") }
            }
        }
    }
}
```

以上命令仅在本地生成仓库与打包归档，公开上传至 Maven Central 为独立的发布操作。需要签名时传入 `-Pmeguviz.sign=true`：在无头 CI 环境中可通过环境变量 `SIGNING_KEY`（ASCII-armored 私钥，支持单行 `\n` 转义）、可选 `SIGNING_KEY_ID` 与 `SIGNING_PASSWORD`（或对应 Gradle 属性 `-PsigningKey` / `-PsigningKeyId` / `-PsigningPassword`）走内存 PGP 签名；未设置 `SIGNING_KEY` 时回退至本机 `useGpgCmd()`。
