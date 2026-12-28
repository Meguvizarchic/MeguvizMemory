import groovy.json.JsonOutput
import groovy.json.JsonSlurper
import java.io.File
import java.security.MessageDigest
import java.util.zip.ZipFile
import javax.inject.Inject
import org.gradle.api.DefaultTask
import org.gradle.api.file.ArchiveOperations
import org.gradle.api.file.DirectoryProperty
import org.gradle.api.file.FileSystemOperations
import org.gradle.api.file.RegularFileProperty
import org.gradle.api.tasks.InputFile
import org.gradle.api.tasks.OutputDirectory
import org.gradle.api.tasks.PathSensitive
import org.gradle.api.tasks.PathSensitivity
import org.gradle.api.tasks.TaskAction
import org.gradle.api.tasks.bundling.AbstractArchiveTask
import org.gradle.api.tasks.bundling.Jar
import org.gradle.api.tasks.bundling.Zip

plugins {
    alias(libs.plugins.android.library)
    `maven-publish`
    signing
}

val publicationVersion = providers.gradleProperty("meguviz.version").orElse("1.2.2")
version = publicationVersion.get()
val centralStagingDir = providers.gradleProperty("centralStagingDir").orElse("../../build/central-staging")
val signCentral = providers.gradleProperty("meguviz.sign").map {
    require(it == "true" || it == "false") { "meguviz.sign must be true or false" }
    it == "true"
}.orElse(false)
val signingKey = providers.gradleProperty("signingKey")
    .orElse(providers.environmentVariable("SIGNING_KEY"))
val signingKeyId = providers.gradleProperty("signingKeyId")
    .orElse(providers.environmentVariable("SIGNING_KEY_ID"))
val signingPassword = providers.gradleProperty("signingPassword")
    .orElse(providers.environmentVariable("SIGNING_PASSWORD"))

// The universal AAR is produced by the repository's frozen candidate tool
// (tools/merge_android_candidate_aar.py), never rebuilt inside Gradle.
val mergedAarFile = rootProject.file("../../build/android-universal/MeguvizMemory-universal.aar")
val mergeScriptFile = rootProject.file("../../tools/merge_android_candidate_aar.py")
val cmakeListsFile = rootProject.file("../../CMakeLists.txt")
val includeDir = rootProject.file("../../include")
val javaSourceDir = rootProject.file("../../adapters/android/java")
val consumerRulesFile = rootProject.file("../../adapters/android/consumer-rules.pro")
val licenseFile = rootProject.file("../../LICENSE")
val licenseApacheNcFile = rootProject.file("../../LICENSE-APACHENC")
val noticeFile = rootProject.file("../../NOTICE")
val llvmNoticeFile = rootProject.file("../../third_party_notices/llvm-NOTICE.txt")
val jniDir = layout.buildDirectory.dir("jni")
val aarMetaInfDir = layout.buildDirectory.dir("aarMetaInf")
val candidateZip = providers.gradleProperty("mgmem.candidateZip")
    .orElse(rootProject.file("../../dist/MeguvizMemory-Android-Candidate.zip").absolutePath)
val candidateZipFile = layout.file(candidateZip.map { rootProject.file(it) })
val candidateSha = providers.gradleProperty("mgmem.candidateSha256").orElse("")
val pythonExecutable = providers.gradleProperty("mgmem.python").orElse(
    providers.provider {
        val isWindows = System.getProperty("os.name", "").lowercase().contains("win")
        val candidates = if (isWindows) listOf("python", "python3") else listOf("python3", "python")
        val pathEntries = System.getenv("PATH").orEmpty()
            .split(File.pathSeparatorChar)
            .filter { it.isNotEmpty() }
        val extensions = if (isWindows) listOf(".exe", ".cmd", ".bat", "") else listOf("")
        candidates.firstOrNull { name ->
            pathEntries.any { dir ->
                extensions.any { ext ->
                    val file = File(dir, name + ext)
                    file.isFile && (isWindows || file.canExecute())
                }
            }
        } ?: candidates.first()
    }
)

fun sha256Hex(file: File): String {
    val digest = MessageDigest.getInstance("SHA-256")
    file.inputStream().use { input ->
        val buffer = ByteArray(65536)
        while (true) {
            val read = input.read(buffer)
            if (read <= 0) break
            digest.update(buffer, 0, read)
        }
    }
    return digest.digest().joinToString("") { "%02x".format(it) }
}

abstract class ExtractJniTask @Inject constructor(
    private val archiveOperations: ArchiveOperations,
    private val fileSystemOperations: FileSystemOperations,
) : DefaultTask() {
    @get:InputFile
    @get:PathSensitive(PathSensitivity.NONE)
    abstract val mergedAar: RegularFileProperty

    @get:OutputDirectory
    abstract val outputDir: DirectoryProperty

    @TaskAction
    fun extract() {
        val aarFile = mergedAar.get().asFile
        val destDir = outputDir.get().asFile
        fileSystemOperations.sync {
            into(destDir)
            from(archiveOperations.zipTree(aarFile)) {
                include("jni/**")
                eachFile {
                    path = relativePath.pathString.removePrefix("jni/")
                }
                includeEmptyDirs = false
            }
        }
    }
}

val verifyProjectVersion = tasks.register("verifyProjectVersion") {
    description = "Verify Gradle publication version matches CMakeLists.txt project VERSION."
    val cmakeFile = cmakeListsFile
    val versionInput = publicationVersion
    inputs.file(cmakeFile)
    inputs.property("version", versionInput)
    doLast {
        val match = Regex("""project\s*\(\s*MeguvizMemory\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)""")
            .find(cmakeFile.readText(Charsets.UTF_8))
            ?: error("Could not locate MeguvizMemory VERSION in ${cmakeFile.absolutePath}")
        val cmakeVersion = match.groupValues[1]
        val gradleVersion = versionInput.get()
        check(cmakeVersion == gradleVersion) {
            "Version mismatch: gradle=$gradleVersion, CMakeLists.txt=$cmakeVersion"
        }
    }
}

val mergeUniversalAar = tasks.register<Exec>("mergeUniversalAar") {
    description = "Merge the frozen candidate ZIP into one universal AAR."
    val zipInput = candidateZipFile
    val shaInput = candidateSha
    val pythonInput = pythonExecutable
    val scriptFile = mergeScriptFile
    val repoRoot = rootProject.file("../..")
    val checkedJavaDir = javaSourceDir
    val checkedIncludeDir = includeDir
    val checkedRulesFile = consumerRulesFile
    val checkedLicenses = listOf(licenseFile, licenseApacheNcFile, noticeFile, llvmNoticeFile)
    val outputAar = mergedAarFile
    inputs.file(zipInput)
    inputs.file(scriptFile)
    inputs.dir(checkedJavaDir)
    inputs.dir(checkedIncludeDir)
    inputs.file(checkedRulesFile)
    inputs.files(checkedLicenses)
    inputs.property("sha", shaInput)
    outputs.file(outputAar)
    doFirst {
        val sha = shaInput.get().trim()
        require(Regex("^[0-9a-f]{64}$").matches(sha)) {
            "Missing or invalid -Pmgmem.candidateSha256=<64-hex> for ${zipInput.get().asFile.absolutePath}"
        }
        val zipFile = zipInput.get().asFile
        require(zipFile.isFile) { "Candidate ZIP not found: ${zipFile.absolutePath}" }
        val actualSha = sha256Hex(zipFile)
        require(actualSha == sha) {
            "Candidate ZIP SHA-256 mismatch: expected $sha, got $actualSha"
        }
        // Lightweight SOURCE.json parity check against current checkout files
        // packaged by Gradle (Java sources, public headers, consumer rules, licenses).
        ZipFile(zipFile).use { archive ->
            val sourceEntry = archive.getEntry("SOURCE.json")
                ?: error("Candidate ZIP missing SOURCE.json")
            val sourceText = archive.getInputStream(sourceEntry).readBytes().toString(Charsets.UTF_8)
            val parsed = JsonSlurper().parseText(sourceText) as? Map<*, *>
                ?: error("Candidate SOURCE.json is not a JSON object")
            val filesNode = parsed["local_source_records"] as? Map<*, *>
                ?: error("Candidate SOURCE.json missing local_source_records object")
            val records = linkedMapOf<String, Pair<Long, String>>()
            for ((k, v) in filesNode) {
                val rel = k as? String ?: continue
                val meta = v as? Map<*, *> ?: continue
                val bytes = (meta["bytes"] as? Number)?.toLong() ?: continue
                val hash = meta["sha256"] as? String ?: continue
                records[rel] = bytes to hash
            }
            require(records.isNotEmpty()) { "Candidate SOURCE.json contains no source records" }
            val checkoutFiles = mutableListOf<File>()
            checkedJavaDir.walkTopDown().filter { it.isFile && it.extension == "java" }.forEach { checkoutFiles.add(it) }
            checkedIncludeDir.walkTopDown().filter { it.isFile }.forEach { checkoutFiles.add(it) }
            checkoutFiles.add(checkedRulesFile)
            checkoutFiles.addAll(checkedLicenses)
            for (file in checkoutFiles) {
                val rel = file.relativeTo(repoRoot).invariantSeparatorsPath
                val expected = records[rel]
                    ?: error("Candidate SOURCE.json missing checkout file $rel")
                val actualBytes = file.length()
                val actualHash = sha256Hex(file)
                require(expected.first == actualBytes && expected.second == actualHash) {
                    "Checkout drift against candidate SOURCE.json for $rel (expected ${expected.second}, got $actualHash)"
                }
            }
        }
        outputAar.parentFile.mkdirs()
        // Delete stale universal AAR under build/ only after preflight checks succeed.
        outputAar.delete()
        commandLine(
            pythonInput.get(),
            scriptFile.absolutePath,
            "--candidate", zipFile.absolutePath,
            "--candidate-sha256", sha,
            "--output", outputAar.absolutePath,
        )
    }
    doLast {
        check(outputAar.isFile) { "mergeUniversalAar produced no AAR" }
    }
}

val extractJni = tasks.register<ExtractJniTask>("extractJni") {
    description = "Extract jni/<abi>/*.so from the merged AAR for packaging."
    dependsOn(mergeUniversalAar)
    mergedAar.set(mergedAarFile)
    outputDir.set(jniDir)
}

val extractAarMetaInf = tasks.register<Sync>("extractAarMetaInf") {
    description = "Extract and verify META-INF license and notice files from the merged AAR."
    dependsOn(mergeUniversalAar)
    val expectedSources = linkedMapOf(
        "META-INF/NOTICE-LLVM.txt" to llvmNoticeFile,
        "META-INF/LICENSE" to licenseFile,
        "META-INF/LICENSE-APACHENC" to licenseApacheNcFile,
        "META-INF/NOTICE" to noticeFile,
    )
    inputs.files(expectedSources.values)
    into(aarMetaInfDir)
    from(zipTree(mergedAarFile)) {
        include(
            "META-INF/NOTICE-LLVM.txt",
            "META-INF/LICENSE",
            "META-INF/LICENSE-APACHENC",
            "META-INF/NOTICE",
        )
        includeEmptyDirs = false
    }
    doLast {
        val outDir = aarMetaInfDir.get().asFile
        for ((rel, source) in expectedSources) {
            val extracted = outDir.resolve(rel)
            check(extracted.isFile) { "Merged AAR missing required $rel" }
            check(extracted.readBytes().contentEquals(source.readBytes())) {
                "Merged AAR $rel differs from repository ${source.name}"
            }
        }
    }
}

android {
    namespace = "io.github.jichuo1.meguviz.memory.android"
    compileSdk {
        version = release(37) {
            minorApiLevel = 2
        }
    }
    buildToolsVersion = "37.0.0"
    ndkVersion = "30.0.16248370"
    defaultConfig {
        minSdk = 27
        consumerProguardFiles(consumerRulesFile)
        aarMetadata {
            minCompileSdk = 27
        }
    }
    packaging {
        jniLibs {
            useLegacyPackaging = false
            keepDebugSymbols += "**/*.so"
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_1_8
        targetCompatibility = JavaVersion.VERSION_1_8
    }
    // Prefab metadata is generated below (generatePrefabTree) and merged
    // into the AAR: AGP's prefabPublishing cannot publish libraries that
    // only exist as prebuilt jniLibs without an externalNativeBuild.
    publishing {
        singleVariant("release") {
            withSourcesJar()
            withJavadocJar()
        }
    }
}

androidComponents {
    onVariants { variant ->
        variant.sources.java?.addStaticSourceDirectory("../../../adapters/android/java")
        variant.sources.jniLibs?.addGeneratedSourceDirectory(extractJni, ExtractJniTask::outputDir)
    }
}

tasks.named("preBuild") { dependsOn(verifyProjectVersion, extractAarMetaInf) }

// Hand-authored Prefab package (schema 1) over the same candidate bytes,
// so CMake consumers can find_package(mgmem-android) and link
// mgmem-android::mgmem / ::mgmem_pressure_jni with the public headers.
val prefabDir = layout.buildDirectory.dir("prefabTree")
val generatePrefabTree = tasks.register("generatePrefabTree") {
    description = "Generate the prefab/ tree merged into the AAR."
    dependsOn(extractJni)
    val headerInputDir = includeDir
    val jniInputDir = extractJni.flatMap { it.outputDir }
    val prefabOutputDir = prefabDir
    val versionInput = publicationVersion
    inputs.dir(jniInputDir)
    inputs.dir(headerInputDir)
    inputs.property("version", versionInput)
    outputs.dir(prefabOutputDir)
    doLast {
        val root = prefabOutputDir.get().asFile
        root.deleteRecursively()
        val prefabRoot = root.resolve("prefab")
        prefabRoot.mkdirs()
        // Prefab package metadata is schema 1 in the current CLI: the
        // dependencies field is mandatory even when empty.
        prefabRoot.resolve("prefab.json").writeText(
            "{\"name\":\"mgmem-android\",\"schema_version\":1,\"dependencies\":[]," +
                "\"version\":${JsonOutput.toJson(versionInput.get())}}\n")
        val modules = linkedMapOf(
            "mgmem" to ("libmgmem.so" to ""),
            "mgmem_pressure_jni" to ("libmgmem_pressure_jni.so" to ":mgmem"),
        )
        val abis = jniInputDir.get().asFile.listFiles { f -> f.isDirectory }
            ?.map { it.name }?.sorted().orEmpty()
        require(abis.isNotEmpty()) { "extractJni produced no ABI directories" }
        for ((module, spec) in modules) {
            val (library, export) = spec
            val moduleDir = prefabRoot.resolve("modules/$module")
            headerInputDir.copyRecursively(moduleDir.resolve("include"), overwrite = true)
            // library_name omitted: it defaults to lib<module>.so, which
            // is exactly the candidate file name for both modules.
            moduleDir.resolve("module.json").writeText(
                "{\"export_libraries\":[" +
                    (if (export.isEmpty()) "" else "\"$export\"") + "],\"android\":{}}\n")
            for (abi in abis) {
                val source = jniInputDir.get().asFile.resolve("$abi/$library")
                require(source.isFile) { "missing $library for $abi" }
                val libDir = moduleDir.resolve("libs/android.$abi")
                libDir.mkdirs()
                source.copyTo(libDir.resolve(library), overwrite = true)
                libDir.resolve("abi.json").writeText(
                    "{\"abi\":\"$abi\",\"api\":27,\"ndk\":30,\"stl\":\"none\"}\n")
            }
        }
    }
}

tasks.withType<AbstractArchiveTask>().configureEach {
    isPreserveFileTimestamps = false
    isReproducibleFileOrder = true
}

// AGP registers the AAR bundling task lazily (its name varies by AGP
// version), so hook every Zip task whose name looks like the AAR bundle.
tasks.withType<Zip>().configureEach {
    if (name.contains("bundle", ignoreCase = true) && name.contains("aar", ignoreCase = true)) {
        dependsOn(generatePrefabTree, extractAarMetaInf)
        from(prefabDir)
        from(aarMetaInfDir)
    }
}

// Inject repository LICENSE, LICENSE-APACHENC, and NOTICE into AGP 9.4.1
// sourceReleaseJar and javaDocReleaseJar (no c++_static in these JARs).
tasks.withType<Jar>().configureEach {
    if (name == "sourceReleaseJar" || name == "javaDocReleaseJar") {
        into("META-INF") {
            from(licenseFile, licenseApacheNcFile, noticeFile)
        }
    }
}

tasks.register("verifyNoExternalRuntime") {
    val runtimeClasspath = configurations.named("releaseRuntimeClasspath")
    doLast {
        check(runtimeClasspath.get().files.isEmpty()) {
            "Android runtime dependencies must be explicitly reviewed before use"
        }
    }
}
tasks.matching { it.name == "preReleaseBuild" }.configureEach {
    dependsOn("verifyNoExternalRuntime")
}

publishing {
    publications {
        register<MavenPublication>("central") {
            groupId = "io.github.jichuo1.meguviz"
            artifactId = "mgmem-android"
            afterEvaluate {
                version = publicationVersion.get()
                from(components["release"])
            }
            pom {
                name = "MeguvizMemory Android"
                description = "Explicit CPU memory domains, bounded Arena and ownership/borrow leases with Android JNI adapters."
                url = "https://github.com/Meguvizarchic/MeguvizMemory"
                licenses {
                    license {
                        name = "AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict)"
                        url = "https://github.com/Meguvizarchic/MeguvizMemory/blob/main/LICENSE"
                        distribution = "repo"
                    }
                    license {
                        name = "Apache 2.0-NC License"
                        url = "https://github.com/Meguvizarchic/MeguvizMemory/blob/main/LICENSE-APACHENC"
                        distribution = "repo"
                    }
                }
                developers { developer { id = "jichuo1"; name = "jichuo1"; url = "https://github.com/jichuo1" } }
                scm {
                    url = "https://github.com/Meguvizarchic/MeguvizMemory"
                    connection = "scm:git:https://github.com/Meguvizarchic/MeguvizMemory.git"
                    developerConnection = "scm:git:ssh://git@github.com/Meguvizarchic/MeguvizMemory.git"
                    tag = "v${publicationVersion.get()}"
                }
            }
        }
    }
    repositories {
        maven {
            name = "CentralStaging"
            url = uri(rootProject.file(centralStagingDir.get()))
        }
    }
}

tasks.matching { it.name == "publishCentralPublicationToCentralStagingRepository" }.configureEach {
    dependsOn("mergeUniversalAar")
}

val centralBundleDir = layout.buildDirectory.dir("central-bundle")
tasks.register<Zip>("bundleCentralPublication") {
    description = "Package staged Maven Central artifacts without maven-metadata.* for Central Portal upload."
    dependsOn("publishCentralPublicationToCentralStagingRepository")
    val ver = publicationVersion
    val stagingRoot = centralStagingDir.map { rootProject.file(it) }
    val requireSig = signCentral
    from(stagingRoot) {
        include("io/github/jichuo1/meguviz/mgmem-android/${ver.get()}/**")
        exclude("**/maven-metadata.xml", "**/maven-metadata.xml.*")
        if (!requireSig.get()) {
            exclude("**/*.asc")
        }
    }
    destinationDirectory.set(centralBundleDir)
    archiveFileName.set(ver.map { "mgmem-android-$it-central-bundle.zip" })
    isPreserveFileTimestamps = false
    isReproducibleFileOrder = true
    doLast {
        val bundle = archiveFile.get().asFile
        val prefix = "io/github/jichuo1/meguviz/mgmem-android/${ver.get()}/"
        val names = mutableSetOf<String>()
        ZipFile(bundle).use { zip ->
            val entries = zip.entries()
            while (entries.hasMoreElements()) {
                val entry = entries.nextElement()
                if (!entry.isDirectory) names.add(entry.name)
            }
        }
        check(names.none { it.contains("maven-metadata") }) {
            "Central Portal bundle must not contain maven-metadata.* files"
        }
        val base = "${prefix}mgmem-android-${ver.get()}"
        val artifacts = listOf(
            "$base.aar",
            "$base.pom",
            "$base.module",
            "$base-sources.jar",
            "$base-javadoc.jar",
        )
        val expected = linkedSetOf<String>()
        for (artifact in artifacts) {
            expected.add(artifact)
            for (ext in listOf(".md5", ".sha1", ".sha256", ".sha512")) {
                expected.add("$artifact$ext")
            }
            if (requireSig.get()) {
                expected.add("$artifact.asc")
            }
        }
        for (item in expected) {
            check(item in names) { "Central bundle missing $item" }
        }
        val unexpected = names - expected
        check(unexpected.isEmpty()) { "Central bundle contains unexpected entries: $unexpected" }
    }
}

if (signCentral.get()) {
    signing {
        val rawKey = signingKey.orNull
        if (!rawKey.isNullOrBlank()) {
            val key = if (!rawKey.contains('\n') && rawKey.contains("\\n")) {
                rawKey.replace("\\n", "\n")
            } else {
                rawKey
            }
            val keyId = signingKeyId.orNull?.takeIf { it.isNotBlank() }
            val password = signingPassword.orNull.orEmpty()
            if (keyId != null) {
                useInMemoryPgpKeys(keyId, key, password)
            } else {
                useInMemoryPgpKeys(key, password)
            }
        } else {
            useGpgCmd()
        }
        sign(publishing.publications["central"])
    }
}
