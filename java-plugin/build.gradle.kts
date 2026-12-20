plugins {
  java
  id("com.gradleup.shadow") version "9.6.1"
}

group = "com.example.tuoni.command.vnc"
version = "0.0.1"

repositories {
  mavenCentral()
}

dependencies {
  testImplementation("com.shelldot:tuoni-plugin-sdk:0.15.0")
  // Match the SDK used by the examples. Tuoni supplies it at runtime.
  // Add any implementation-only parser/library dependencies explicitly and package
  // their runtime classes in the distributed plugin; compileOnly is appropriate for
  // the host-provided SDK, not a new private dependency. See docs/building.md.
  compileOnly("com.shelldot:tuoni-plugin-sdk:0.15.0")
  implementation("tools.jackson.core:jackson-databind:3.2.4")
}

tasks.compileJava {
  options.release = 25
}

tasks.jar {
  archiveClassifier.set("shallow")
  // TODO: Replace the plugin identity before distributing your plugin.
  // These manifest attributes identify the provider to Tuoni, independently of its
  // command name and Java package. Choose a unique stable Plugin-Id, keep the version
  // aligned with project.version, and supply the actual provider/name/description/URL.
  // Preserve the service-provider registration and native resource names when
  // renaming the scaffold, or update their Java/build consumers together.
  manifest {
    attributes(
        "Plugin-Id" to "example.command.vnc",
        "Plugin-Version" to project.version.toString(),
        "Plugin-Provider" to "example",
        "Plugin-Name" to "Vnc Command Plugin",
        "Plugin-Description" to "Current-user VNC tunneled through a Tuoni beacon",
        "Plugin-Url" to "https://example.com"
    )
  }
}

tasks.shadowJar {
  archiveClassifier.set("")
  filesMatching("META-INF/services/**") {
    duplicatesStrategy = DuplicatesStrategy.INCLUDE
  }
  mergeServiceFiles()
}

tasks.assemble { dependsOn(tasks.shadowJar) }

val managedArtifacts = mapOf(
    "../exec-code/win/bin/Release/dotnet-exe/command-vnc-execunit.dotnet_exe" to "command-vnc.dotnet_exe",
    "../exec-code/win/bin/Release/dotnet-dll/command-vnc-execunit.dotnet_dll" to "command-vnc.dotnet_dll",
    "../exec-code/win/bin/Release/dotnet-dll/command-vnc-execunit.dotnet_dll_method" to "command-vnc.dotnet_dll_method"
)

val execUnitFormatsCheck = tasks.register<JavaExec>("execUnitFormatsCheck") {
  dependsOn(tasks.testClasses)
  classpath = sourceSets.test.get().runtimeClasspath
  mainClass.set("com.example.tuoni.command.vnc.ExecUnitFormatsCheck")
}

val vncJavaCheck = tasks.register<JavaExec>("vncJavaCheck") {
  dependsOn(tasks.testClasses)
  classpath = sourceSets.test.get().runtimeClasspath
  mainClass.set("com.example.tuoni.command.vnc.VncJavaCheck")
}

val vncIsolatedJarCheck = tasks.register<JavaExec>("vncIsolatedJarCheck") {
  dependsOn(tasks.shadowJar, tasks.testClasses)
  classpath = sourceSets.test.get().output
  mainClass.set("com.example.tuoni.command.vnc.VncIsolatedJarCheck")
  doFirst {
    systemProperty(
        "vnc.plugin.jar", tasks.shadowJar.get().archiveFile.get().asFile.absolutePath)
    val hostJars = configurations.testRuntimeClasspath.get().files.filter {
      it.name.startsWith("tuoni-plugin-sdk-") || it.name.startsWith("slf4j-api-")
          || it.name.startsWith("pf4j-")
    }
    require(hostJars.any { it.name.startsWith("tuoni-plugin-sdk-0.15.0") }) {
      "SDK 0.15.0 is missing from the isolated host-contract classpath"
    }
    systemProperty("vnc.host.classpath", hostJars.joinToString(System.getProperty("path.separator")))
  }
}

tasks.check { dependsOn(execUnitFormatsCheck, vncJavaCheck, vncIsolatedJarCheck) }

// This standalone check has a main method; it is not a JUnit test class.
tasks.test {
  exclude("**/ExecUnitFormatsCheck*.class", "**/VncJavaCheck*.class",
      "**/VncIsolatedJarCheck*.class")
}

val windowsNativeArtifacts = listOf(
    "command-vnc.native32_dll", "command-vnc.native64_dll",
    "command-vnc.native32_shellcode", "command-vnc.native64_shellcode")

tasks.processResources {
  from("../exec-code/win-native/build") {
    include(windowsNativeArtifacts)
  }
  managedArtifacts.forEach { (source, resource) ->
    from(source) { rename { resource } }
  }
  // Bundle rebuilt exec-unit artifacts at the exact classpath paths consumed by
  // VncCommand. Java compilation cannot establish that these bytes implement
  // the requested native behavior; keep every exec-unit build in the build workflow.
  from("../exec-code/linux/build") {
    include("command-vnc-linux.native64_so")
  }
  doFirst {
    windowsNativeArtifacts.forEach { name ->
      val artifact = file("../exec-code/win-native/build/$name")
      if (!artifact.isFile || artifact.length() == 0L) {
        throw GradleException("Missing or empty ${artifact.path}; run make build-windows-native first.")
      }
    }
    managedArtifacts.keys.forEach { source ->
      val artifact = file(source)
      if (!artifact.isFile || artifact.length() == 0L) {
        throw GradleException("Missing or empty ${artifact.path}; build both managed ExecUnitFormat variants first.")
      }
    }
    val native = file("../exec-code/linux/build/command-vnc-linux.native64_so")
    if (!native.isFile || native.length() == 0L) {
      throw GradleException("Missing or empty ${native.path}; run make build-linux first.")
    }
  }
}
