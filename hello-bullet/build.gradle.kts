plugins {
    alias(libs.plugins.android.application)
}
android {
    namespace = "com.example.hellodigitalis.hellobullet"
    compileSdk = 37
    defaultConfig {
        applicationId = "com.example.hellodigitalis.hellobullet"
        minSdk = 24
        targetSdk = 35
        versionCode = 1
        versionName = "1.0"
        ndk { abiFilters += "arm64-v8a" }
        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_1_8
        targetCompatibility = JavaVersion.VERSION_1_8
    }
    buildTypes { release { isMinifyEnabled = false } }
    // The two libGDX classifier jars below pack their .so FLAT at the jar root
    // (libgdx.so / libgdx-bullet.so), NOT under jni/arm64-v8a/, so AGP does not
    // auto-merge them into the APK. The extractGdxNatives task (defined after
    // this block) unpacks them into build/jniLibs/arm64-v8a/; wire that dir as
    // an extra jniLibs source set so AGP packages the .so into lib/arm64-v8a/.
    sourceSets["main"].jniLibs.directories.add(layout.buildDirectory.dir("jniLibs").get().asFile.absolutePath)
}

// A separate configuration holds the natives-classifier jars so they reach the
// extraction task WITHOUT landing on the compile/runtime classpath (their flat
// .so payload must not leak into mergeJavaRes).
val nativesArm64: Configuration = configurations.create("nativesArm64")

dependencies {
    implementation(libs.material)
    implementation(libs.androidx.appcompat)
    implementation(libs.androidx.constraintlayout)

    // libGDX Bullet bindings — the native rigid-body physics engine (Bullet, C++).
    // Stepping a dynamics world runs Bullet's collision + constraint-solver
    // FP/SIMD math under Berberis translation.
    implementation("com.badlogicgames.gdx:gdx:1.14.2")
    implementation("com.badlogicgames.gdx:gdx-bullet:1.14.2")

    // The arm64-v8a natives (libgdx.so, libgdx-bullet.so) are packed flat at
    // the jar root; extractGdxNatives copies them into build/jniLibs/arm64-v8a/.
    nativesArm64("com.badlogicgames.gdx:gdx-platform:1.14.2:natives-arm64-v8a")
    nativesArm64("com.badlogicgames.gdx:gdx-bullet-platform:1.14.2:natives-arm64-v8a")

    androidTestImplementation(project(":status-test-lib"))
}

// Unpack every *.so from the flat natives jars into build/jniLibs/arm64-v8a/,
// where the jniLibs.srcDir wired above hands them to AGP for APK packaging.
val extractGdxNatives = tasks.register<Copy>("extractGdxNatives") {
    from(nativesArm64.elements.map { jars -> jars.map { zipTree(it) } }) {
        include("*.so")
    }
    into(layout.buildDirectory.dir("jniLibs/arm64-v8a"))
}

tasks.named("preBuild").configure { dependsOn(extractGdxNatives) }
