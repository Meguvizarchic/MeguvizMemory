plugins {
    alias(libs.plugins.android.library)
    `maven-publish`
    signing
}

val publicationVersion = providers.gradleProperty("meguviz.version").orElse("1.2.2")
val centralStagingDir = providers.gradleProperty("centralStagingDir").orElse("../../build/central-staging")
val signCentral = providers.gradleProperty("meguviz.sign").map {
    require(it == "true" || it == "false") { "meguviz.sign must be true or false" }
    it == "true"
}.orElse(false)

// The universal AAR is produced by the repository's frozen candidate tool
// (tools/merge_android_candidate_aar.py), never rebuilt inside Gradle.
val mergedAarFile = rootProject.file("../../dist/MeguvizMemory-universal.aar")
val mergeScriptFile = rootProject.file("../../tools/merge_android_candidate_aar.py")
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
            .split(java.io.File.pathSeparatorChar)
            .filter { it.isNotEmpty() }
        val extensions = if (isWindows) listOf(".exe", ".cmd", ".bat", "") else listOf("")
        candidates.firstOrNull { name ->
            pathEntries.any { dir ->
                extensions.any { ext ->
                    val file = java.io.File(dir, name + ext)
                    file.isFile && (isWindows || file.canExecute())
                }
            }
        } ?: candidates.first()
    }
)

fun sha256Hex(file: java.io.File): String {
    val digest = java.security.MessageDigest.getInstance("SHA-256")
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
        java.util.zip.ZipFile(zipFile).use { archive ->
            val sourceEntry = archive.getEntry("SOURCE.json")
                ?: error("Candidate ZIP missing SOURCE.json")
            val sourceText = archive.getInputStream(sourceEntry).readBytes().toString(Charsets.UTF_8)
            val recordPattern = Regex(
                """"([^"]+)"\s*:\s*\{\s*"bytes"\s*:\s*(\d+)\s*,\s*"sha256"\s*:\s*"([0-9a-f]{64})"\s*\}"""
            )
            val records = linkedMapOf<String, Pair<Long, String>>()
            for (match in recordPattern.findAll(sourceText)) {
                records[match.groupValues[1]] = match.groupValues[2].toLong() to match.groupValues[3]
            }
            require(records.isNotEmpty()) { "Candidate SOURCE.json contains no source records" }
            val checkoutFiles = mutableListOf<java.io.File>()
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
        // Delete stale universal AAR only after preflight identity and source checks succeed.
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

val extractJni = tasks.register<Sync>("extractJni") {
    description = "Extract jni/<abi>/*.so from the merged AAR for packaging."
    dependsOn(mergeUniversalAar)
    into(jniDir)
    from(zipTree(mergedAarFile)) {
        include("jni/**")
        eachFile {
            path = relativePath.pathString.removePrefix("jni/")
        }
        includeEmptyDirs = false
    }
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
    sourceSets {
        getByName("main") {
            java.srcDirs("../../../adapters/android/java")
            @Suppress("DEPRECATION")
            jniLibs.srcDirs(jniDir)
        }
    }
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

tasks.withType<Javadoc>().configureEach {
    isFailOnError = true
    options.encoding = "UTF-8"
    (options as StandardJavadocDocletOptions).addStringOption("Xdoclint:none", "-quiet")
}

tasks.named("preBuild") { dependsOn(extractJni, extractAarMetaInf) }

// Hand-authored Prefab package (schema 1) over the same candidate bytes,
// so CMake consumers can find_package(mgmem-android) and link
// mgmem-android::mgmem / ::mgmem_pressure_jni with the public headers.
val prefabDir = layout.buildDirectory.dir("prefabTree")
val generatePrefabTree = tasks.register("generatePrefabTree") {
    description = "Generate the prefab/ tree merged into the AAR."
    dependsOn(extractJni)
    val headerInputDir = includeDir
    val jniInputDir = jniDir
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
                "\"version\":\"${versionInput.get()}\"}\n")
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

// AGP registers the AAR bundling task lazily (its name varies by AGP
// version), so hook every Zip task whose name looks like the AAR bundle.
tasks.withType<org.gradle.api.tasks.bundling.Zip>().configureEach {
    if (name.contains("bundle", ignoreCase = true) && name.contains("aar", ignoreCase = true)) {
        dependsOn(generatePrefabTree, extractAarMetaInf)
        from(prefabDir)
        from(aarMetaInfDir)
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
                licenses { license { name = "AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict)"; url = "https://github.com/Meguvizarchic/MeguvizMemory/blob/main/LICENSE"; distribution = "repo" }; license { name = "Apache 2.0-NC License"; url = "https://github.com/Meguvizarchic/MeguvizMemory/blob/main/LICENSE-APACHENC"; distribution = "repo" } }
                developers { developer { id = "jichuo1"; name = "jichuo1"; url = "https://github.com/jichuo1" } }
                scm {
                    url = "https://github.com/Meguvizarchic/MeguvizMemory"
                    connection = "scm:git:https://github.com/Meguvizarchic/MeguvizMemory.git"
                    developerConnection = "scm:git:ssh://git@github.com/Meguvizarchic/MeguvizMemory.git"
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
if (signCentral.get()) {
    signing {
        useGpgCmd()
        sign(publishing.publications["central"])
    }
}
