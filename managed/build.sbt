import better.files.File.OpenOptions
import jline.console.ConsoleReader
import play.sbt.PlayImport.PlayKeys.{playInteractionMode, playMonitoredFiles}
import play.sbt.PlayInteractionMode

import java.io.File
import java.nio.charset.StandardCharsets
import java.nio.file.{FileSystems, Files, Paths}
import sbt.complete.Parsers.spaceDelimited
import sbt.Tests.*
import sbt.nio.file.FileAttributes

import java.util.stream.Collectors
import scala.collection.JavaConverters.*
import scala.sys.process.Process
import scala.sys.process.*



// ------------------------------------------------------------------------------------------------
// Constants
// ------------------------------------------------------------------------------------------------

// Use this to enable debug logging in this script.
lazy val YB_DEBUG_ENABLED = strToBool(System.getenv("YB_BUILD_SBT_DEBUG"))

// ------------------------------------------------------------------------------------------------
// Functions
// ------------------------------------------------------------------------------------------------

def normalizeEnvVarValue(value: String): String = {
  if (value == null) null else value.trim()
}

def strToBool(s: String, default: Boolean = false): Boolean = {
  if (s == null) default
  else {
    val normalizedStr = normalizeEnvVarValue(s)
    normalizedStr != null && (normalizedStr.toLowerCase() == "true" || normalizedStr == "1")
  }
}

def ybLog(s: String): Unit = {
  println("[Yugabyte sbt log] " + s)
}

// Buffer the child output so a failure can quote the actual error, not just the exit code.
def runCapturingOutput(command: String, cwd: java.io.File): (Int, Seq[String]) = {
  val output = scala.collection.mutable.ListBuffer.empty[String]
  def record(line: String): Unit = output.synchronized {
    println(line)
    output += line
  }
  val status = Process(command, cwd).!(ProcessLogger(record, record))
  (status, output.toList)
}

def buildError(what: String, status: Int, output: Seq[String]): String = {
  val tail = output.takeRight(30)
  s"$what failed with exit code $status." +
    (if (tail.isEmpty) "" else s" Last ${tail.size} line(s) of output:\n" + tail.mkString("\n"))
}

def getEnvVar(envVarName: String): String = {
  val envVarValue = System.getenv(envVarName)
  val strValue = normalizeEnvVarValue(envVarValue)
  if (YB_DEBUG_ENABLED) {
    ybLog("getEnvVar: envVarName=" + envVarName + ", strValue=" + strValue)
  }
  strValue
}

def getBoolEnvVar(envVarName: String): Boolean = {
  val strValue = getEnvVar(envVarName)
  val boolValue = strToBool(strValue)
  if (YB_DEBUG_ENABLED) {
    ybLog("getBoolEnvVar: envVarName=" + envVarName + ", boolValue=" + boolValue)
  }
  boolValue
}

def isDefined(s: String): Boolean = {
  s != null && normalizeEnvVarValue(s).nonEmpty
}

def validateResolver(
    resolver: Seq[sbt.Resolver],
    description: String): Seq[sbt.Resolver] = {
  if (resolver == null) {
    throw new AssertionError("Undefined resolver: " + description)
  }
  // We are logging this even in non-debug mode, because these log messages are very useful and
  // only one message is logged per resolver.
  ybLog("[Resolver] " + description + ": " + resolver)
  resolver
}


// ------------------------------------------------------------------------------------------------
// Task Keys
// ------------------------------------------------------------------------------------------------

lazy val cleanPlatform = taskKey[Int]("Clean Yugabyte Platform")

lazy val compilePlatform = taskKey[Int]("Compile Yugabyte Platform")

lazy val runPlatformTask = taskKey[Unit]("Run Yugabyte Platform helper task")

lazy val runPlatform = inputKey[Unit]("Run Yugabyte Platform with UI")

lazy val consoleSetting = settingKey[PlayInteractionMode]("custom console setting")

lazy val versionGenerate = taskKey[Int]("Add version_metadata.json file")

lazy val buildVenv = taskKey[Int]("Build venv")
lazy val generateCrdObjects = taskKey[Int]("Generating CRD classes..")
lazy val generateOssConfig = taskKey[Int]("Generating OSS class.")
lazy val buildDependentArtifacts = taskKey[Int]("Build dependent artifacts")
lazy val releaseModulesLocally = taskKey[Int]("Release modules locally")
lazy val testDependentArtifacts = taskKey[Int]("Test dependent artifacts")
lazy val downloadThirdPartyDeps = taskKey[Int]("Downloading thirdparty dependencies")
lazy val devSpaceReload = taskKey[Int]("Do a build without UI for DevSpace and reload")

lazy val cleanUI = taskKey[Int]("Clean UI")
lazy val cleanVenv = taskKey[Int]("Clean venv")
lazy val cleanModules = taskKey[Int]("Clean modules")
lazy val cleanCrd = taskKey[Int]("Clean CRD")
lazy val cleanOperatorConfig = taskKey[Unit]("Clean OperatorConfig")
lazy val cleanThirdParty = taskKey[Unit]("Clean ThirdParty Downloaded Marker")

// ------------------------------------------------------------------------------------------------
// Main build.sbt script
// ------------------------------------------------------------------------------------------------

name := "yugaware"
generateReverseRouter := false

def commonSettings = Seq(
  scalaVersion := "2.13.12",
  useCoursier := false
)

lazy val TestLocalProviderSuite = config("testLocalSuite") extend(Test)
lazy val TestQuickSuite = config("testQuickSuite") extend(Test)
lazy val TestRetrySuite = config("testRetrySuite") extend(Test)
lazy val root = (project in file("."))
  .enablePlugins(PlayJava, PlayEbean, SbtWeb, JavaAppPackaging, JavaAgent)
  .configs(TestLocalProviderSuite, TestQuickSuite, TestRetrySuite)
  .disablePlugins(PlayLayoutPlugin)
  .settings(commonSettings)
  .settings(
    inConfig(TestLocalProviderSuite)(Defaults.testTasks),
    inConfig(TestQuickSuite)(Defaults.testTasks),
    inConfig(TestRetrySuite)(Defaults.testTasks)
  )
  .settings(commands += Command.command("deflake") { state =>
    "test" :: "deflake" :: state
  })
  .settings(commands += Command.args("deflakeOne", "<arg>") { (state, args) =>
    "testOnly " + args.mkString(" ") :: "deflakeOne " + args.mkString(" "):: state
  })

javacOptions ++= Seq("-source", "17", "-target", "17")

// The packages whose classes the Ebean agent enhances after compiling, ebean.default from the
// config by default. api.v2 has no entities, only @Transactional methods; it isn't added to
// ebean.default, from which Play loads every class at startup. The agent then enhances
// @Transactional only in the transactional-packages of src/main/resources/ebean.mf.
// Prepended: enhancement silently stops at the first package that has no directory under
// classDirectory, such as org.yb.perf_advisor, which comes from a jar.
Compile / playEbeanModels := "api.v2.*" +: (Compile / playEbeanModels).value

// This is for dev-mode server. In dev-mode, the play server is started before the files are compiled.
// Hence, the application files are not available in the path. For prod, It is in reference.conf file.
PlayKeys.devSettings += "play.pekko.dev-mode.pekko.coordinated-shutdown.phases.before-service-unbind.timeout" -> "150s"
PlayKeys.devSettings += "play.pekko.dev-mode.pekko.coordinated-shutdown.phases.service-requests-done.timeout" -> "150s"

Compile / managedClasspath += baseDirectory.value / "target/scala-2.13/"
version := sys.process.Process("cat version.txt").lineStream_!.head
Global / onChangedBuildSource := ReloadOnSourceChanges

// Flyway 10+ ships database support as separate modules; the postgresql one is required.
val flywayVersion = "13.8.0"
val bouncyCastleFipsVersion = "2.1.3"
val bouncyCastleUtilFipsVersion = "2.1.8"

libraryDependencies ++= Seq(
  javaJdbc,
  caffeine,
  javaWs,
  filters,
  guice,
  "org.postgresql" % "postgresql" % "42.7.15",
  "net.logstash.logback" % "logstash-logback-encoder" % "8.1",
  "ch.qos.logback" % "logback-classic" % "1.6.8",
  "org.codehaus.janino" % "janino" % "3.1.9",
  "org.apache.commons" % "commons-lang3" % "3.20.0",
  "org.apache.commons" % "commons-collections4" % "4.4",
  "org.apache.commons" % "commons-compress" % "1.27.1",
  "org.apache.commons" % "commons-csv" % "1.13.0",
  "org.apache.httpcomponents.core5" % "httpcore5" % "5.4.3",
  "org.apache.httpcomponents.core5" % "httpcore5-h2" % "5.4.3",
  "org.apache.httpcomponents.client5" % "httpclient5" % "5.6.4",
  "org.apache.mina" % "mina-core" % "2.2.9",
  "org.flywaydb" % "flyway-core" % flywayVersion,
  "org.flywaydb" % "flyway-database-postgresql" % flywayVersion,
  // https://github.com/YugaByte/cassandra-java-driver/releases
  "com.yugabyte" % "java-driver-core" % "4.15.0-yb-3",
  "org.yaml" % "snakeyaml" % "2.1",
  // bc-fips is the FIPS 140-3 validated module itself, so it does not track latest. 2.1.3 is a
  // patch release of 2.1.1 (CMVP certificate #4943), which Bouncy Castle permits in its place; it
  // fixes CVE-2026-8798, an unbounded RDSEED retry in the native entropy code. The rest are outside
  // the validated boundary and track latest. See the dependencyOverrides below - declaring them is
  // not enough.
  "org.bouncycastle" % "bc-fips" % bouncyCastleFipsVersion,
  "org.bouncycastle" % "bcutil-fips" % bouncyCastleUtilFipsVersion,
  "org.bouncycastle" % "bcpkix-fips" % "2.1.12",
  "org.bouncycastle" % "bctls-fips" % "2.1.24",
  "org.mindrot" % "jbcrypt" % "0.4",
  // Only the crypto module is used (Encryptors, BCrypt). It has no Spring dependencies, so taking
  // it alone keeps spring-security-core and spring-expression out of the image. Ciphertext and
  // bcrypt hashes written by 5.8.x read back unchanged on 6.5.x.
  "org.springframework.security" % "spring-security-crypto" % "6.5.11",
  // AWS SDK 2.x dependencies
  "software.amazon.awssdk" % "bom" % "2.29.52" pomOnly(),
  "software.amazon.awssdk" % "core" % "2.29.52",
  "software.amazon.awssdk" % "ec2" % "2.29.52",
  "software.amazon.awssdk" % "kms" % "2.29.52",
  "software.amazon.awssdk" % "iam" % "2.29.52",
  "software.amazon.awssdk" % "sts" % "2.29.52",
  "software.amazon.awssdk" % "s3" % "2.29.52",
  "software.amazon.awssdk" % "elasticloadbalancingv2" % "2.29.52",
  "software.amazon.awssdk" % "route53" % "2.29.52",
  "software.amazon.awssdk" % "cloudtrail" % "2.29.52",
  "net.minidev" % "json-smart" % "2.6.1",
  "com.cronutils" % "cron-utils" % "9.1.6",
  // Be careful when changing azure library versions.
  // Make sure all itests and existing functionality works as expected.
  // Used below azure versions from azure-sdk-bom:1.2.6
  "com.azure" % "azure-core-http-netty" % "1.16.2",
  "com.azure" % "azure-core" % "1.57.0",
  "com.azure" % "azure-identity" % "1.18.1",
  "com.azure" % "azure-security-keyvault-keys" % "4.10.6",
  "com.azure" % "azure-storage-blob" % "12.31.3",
  "com.azure" % "azure-storage-blob-batch" % "12.27.3",
  "com.azure.resourcemanager" % "azure-resourcemanager" % "2.55.0",
  "com.azure.resourcemanager" % "azure-resourcemanager-marketplaceordering" % "1.0.0",
  "com.github.seancfoley" % "ipaddress" % "2.0.1",
  "jakarta.mail" % "jakarta.mail-api" % "2.1.2",
  "org.eclipse.angus" % "jakarta.mail" % "2.0.5",
  "javax.validation" % "validation-api" % "2.0.1.Final",
  "io.prometheus" % "prometheus-metrics-core" % "1.4.3",
  "io.prometheus" % "prometheus-metrics-exporter-httpserver" % "1.4.3",
  "org.glassfish.jaxb" % "jaxb-runtime" % "2.3.2",
  // pac4j and nimbusds libraries need to be upgraded together.
  "org.pac4j" %% "play-pac4j" % "13.0.3-PLAY3.0",
  "org.pac4j" % "pac4j-oauth" % "6.5.9" exclude("commons-io" , "commons-io"),
  "org.pac4j" % "pac4j-oidc" % "6.5.9"  exclude("commons-io" , "commons-io"),
  "com.nimbusds" % "nimbus-jose-jwt" % "10.9.1",
  "com.nimbusds" % "oauth2-oidc-sdk" % "11.38.2",
  "commons-validator" % "commons-validator" % "1.10.0",
  "org.apache.velocity" % "velocity-engine-core" % "2.4.1",
  "com.fasterxml.woodstox" % "woodstox-core" % "6.4.0",
  "com.jayway.jsonpath" % "json-path" % "2.9.0",
  "commons-io" % "commons-io" % "2.15.1",
  "commons-codec" % "commons-codec" % "1.16.0",
  "com.google.apis" % "google-api-services-compute" % "v1-rev20241008-2.0.0",
  "com.google.apis" % "google-api-services-iam" % "v1-rev20240918-2.0.0",
  "com.google.cloud" % "google-cloud-compute" % "1.88.0",
  "com.google.cloud" % "google-cloud-storage" % "2.69.0",
  "com.google.cloud" % "google-cloud-kms" % "2.81.0",
  "com.google.cloud" % "google-cloud-resourcemanager" % "1.80.0",
  "com.google.cloud" % "google-cloud-logging" % "3.23.7",
  "com.google.oauth-client" % "google-oauth-client" % "1.35.0",
  "com.oracle.oci.sdk" % "oci-java-sdk-common" % "3.77.2",
  "com.oracle.oci.sdk" % "oci-java-sdk-core" % "3.77.2",
  "com.oracle.oci.sdk" % "oci-java-sdk-dns" % "3.77.2",
  "com.oracle.oci.sdk" % "oci-java-sdk-identity" % "3.77.2",
  "com.oracle.oci.sdk" % "oci-java-sdk-keymanagement" % "3.77.2",
  "com.oracle.oci.sdk" % "oci-java-sdk-vault" % "3.77.2",
  "com.oracle.oci.sdk" % "oci-java-sdk-common-httpclient-jersey" % "3.77.2",
  "com.oracle.oci.sdk" % "oci-java-sdk-objectstorage" % "3.77.2",
  "org.projectlombok" % "lombok" % "1.18.48",
  "com.squareup.okhttp3" % "okhttp" % "4.12.0",
  "com.fasterxml.jackson.dataformat" % "jackson-dataformat-xml" % "3.1.0",
  // Compatible with protoc 33.0 https://protobuf.dev/support/version-support/
  "com.google.protobuf" % "protobuf-java" % "4.33.0",
  "com.google.protobuf" % "protobuf-java-util" % "4.33.0",
  "org.xerial.snappy" % "snappy-java" % "1.1.10.12",
  "io.kamon" %% "kamon-bundle" % "2.7.5",
  "io.kamon" %% "kamon-prometheus" % "2.7.5",
  "org.unix4j" % "unix4j-command" % "0.6",
  "com.bettercloud" % "vault-java-driver" % "5.1.0",
  "org.apache.directory.api" % "api-all" % "2.1.7",
  "io.fabric8" % "crd-generator-apt" % "6.14.0",
  "io.fabric8" % "kubernetes-client" % "6.14.0",
  "io.fabric8" % "kubernetes-client-api" % "6.14.0",
  "io.fabric8" % "kubernetes-model-core" % "6.14.0",
  "org.modelmapper" % "modelmapper" % "2.4.4",
  // Used by the generated v2 server models (JsonNullable); was only pulled in transitively before.
  "org.openapitools" % "jackson-databind-nullable" % "0.2.3",
  "javax.xml.bind" % "jaxb-api" % "2.3.1",
  "io.jsonwebtoken" % "jjwt-api" % "0.11.5",
  "io.jsonwebtoken" % "jjwt-impl" % "0.11.5",
  "io.jsonwebtoken" % "jjwt-jackson" % "0.11.5",
  "io.swagger" % "swagger-annotations" % "1.6.1", // needed for annotations in prod code
  "de.dentrassi.crypto" % "pem-keystore" % "3.0.0",
  // Prod dependency temporary as we use HSQLDB as a dummy perf_advisor DB for YBM scenario
  // Remove once YBM starts using real PG DB.
  "org.hsqldb" % "hsqldb" % "2.7.1",
  "org.mapstruct" %"mapstruct" % "1.5.5.Final",
  "org.mapstruct" %"mapstruct-processor" % "1.5.5.Final",
  "org.projectlombok" %"lombok-mapstruct-binding" % "0.2.0",
  // ---------------------------------------------------------------------------------------------//
  //                                   TEST DEPENDENCIES                                          //
  // ---------------------------------------------------------------------------------------------//
  "org.mockito" % "mockito-core" % "5.3.1" % Test,
  "org.mockito" % "mockito-inline" % "5.2.0" % Test,
  "org.mindrot" % "jbcrypt" % "0.4" % Test,
  "org.hamcrest" % "hamcrest-core" % "2.2" % Test,
  "pl.pragmatists" % "JUnitParams" % "1.1.1" % Test,
  "com.icegreen" % "greenmail" % "2.0.1" % Test,
  "com.icegreen" % "greenmail-junit4" % "2.0.1" % Test,
  "com.squareup.okhttp3" % "mockwebserver" % "4.9.2" % Test,
  "io.grpc" % "grpc-testing" % "1.67.1" % Test,
  "io.grpc" % "grpc-inprocess" % "1.67.1" % Test,
  "io.zonky.test" % "embedded-postgres" % "2.0.1" % Test,
  // embedded-postgres only pulls the darwin-amd64 binaries by default, which forces Apple Silicon
  // machines to run Postgres under Rosetta (very slow initdb/startup, and flaky). Add the native
  // aarch64 binaries (same PG 14.5) so the embedded server starts natively there.
  "io.zonky.test.postgres" % "embedded-postgres-binaries-darwin-arm64v8" % "14.5.0" % Test,
  "org.springframework" % "spring-test" % "5.3.9" % Test,
  "com.yugabyte" % "yba-client-v2" % "1.8.29" % Test,
  // yba-client-v2's ApiClient registers MultiPartFeature. The POM it installs is the shade
  // plugin's dependency-reduced one, which drops all compile deps, so declare this one here.
  "org.glassfish.jersey.media" % "jersey-media-multipart" % "2.41" % Test,
  "io.fabric8" % "kubernetes-server-mock" % "6.14.0" % Test
)

// Clear default resolvers.
appResolvers := None
bootResolvers := None
otherResolvers := Seq()


lazy val ybMvnLocalRepoEnvVarName = "YB_MVN_LOCAL_REPO"
lazy val ybLocalResolverDescription =
    "Local resolver (path can be customized with " +
    ybMvnLocalRepoEnvVarName + ")"
lazy val ybLocalResolver = {
  val localMavenRepo = getEnvVar(ybMvnLocalRepoEnvVarName)
  if (isDefined(localMavenRepo)) {
    val desc = "Custom local Maven repo at " + localMavenRepo
    Seq(desc at "file://" + localMavenRepo)
  } else {
    Seq(Resolver.mavenLocal)
  }
}

// Whether to use local maven repo to retrieve artifacts (used for yb-client).
lazy val ybUseMavenLocalEnvVarName = "USE_MAVEN_LOCAL"
lazy val mavenLocal = getBoolEnvVar(ybUseMavenLocalEnvVarName)
lazy val ybMvnSnapshotUrlEnvVarName = "YB_MVN_SNAPSHOT_URL"

lazy val ybClientSnapshotResolverDescription =
    "Snapshot resolver for yb-client jar (used when " + ybUseMavenLocalEnvVarName + " is not " +
    "set, mostly during local development, configured with " + ybMvnSnapshotUrlEnvVarName + ")"

lazy val ybClientSnapshotResolver = {
  if (mavenLocal) {
    Seq()
  } else {
    val ybMavenSnapshotUrl = getEnvVar(ybMvnSnapshotUrlEnvVarName)
    if (isDefined(ybMavenSnapshotUrl)) {
      Seq(("Yugabyte Maven Snapshots" at ybMavenSnapshotUrl).withAllowInsecureProtocol(true))
    } else {
      Seq()
    }
  }
}

lazy val ybPublicSnapshotResolverDescription =
    "Public snapshot resolver for yb-client jar"

lazy val ybPublicSnapshotResolver = {
  val ybPublicSnapshotUrl = "https://repository.yugabyte.com/maven/"
  Seq("Yugabyte Public Maven Snapshots" at ybPublicSnapshotUrl)
}

// Custom remote maven repository to retrieve library dependencies from.
lazy val ybMvnCacheUrlEnvVarName = "YB_MVN_CACHE_URL"
lazy val ybMvnCacheUrl = getEnvVar(ybMvnCacheUrlEnvVarName)
lazy val mavenCacheServerResolverDescription =
    "Maven cache server (such as Nexus or Artifactory), specified by " + ybMvnCacheUrlEnvVarName
lazy val mavenCacheServerResolver = {
  if (isDefined(ybMvnCacheUrl)) {
    Seq(("Yugabyte Maven Cache" at ybMvnCacheUrl).withAllowInsecureProtocol(true))
  } else {
    Seq()
  }
}

// Override default resolver order.

// We put the local resolver because of a weird issue that happens on Jenkins. We somehow end up
// with only the .pom file but not the .jar file downloaded to the local Maven repo for the
// com.fasterxml.jackson.core#jackson-core;2.9.9 artifact, and then sbt 0.13.15 fails with the
// error below. When this issue is resolved, we can put the local resolver first to use cached
// jars as much as possible.
// https://gist.githubusercontent.com/mbautin/61a505cc9d35833d37557c9762130fd0/raw

externalResolvers := {
  validateResolver(mavenCacheServerResolver, mavenCacheServerResolverDescription) ++
  validateResolver(ybLocalResolver, ybLocalResolverDescription) ++
  validateResolver(externalResolvers.value, "Default resolver") ++
  validateResolver(ybClientSnapshotResolver, ybClientSnapshotResolverDescription) ++
  validateResolver(ybPublicSnapshotResolver, ybPublicSnapshotResolverDescription)
}

(Compile / compile) := (Compile / compile).dependsOn(buildDependentArtifacts).value
// The support bundle Go helpers aren't Maven modules, so mvn test never reaches them. Their tests
// run after the Java tests, and a failure fails `sbt test`. testDependentArtifacts can't carry
// this: sbt ignores its exit status.
(Test / test) := {
  val javaTests = (Test / test).dependsOn(testDependentArtifacts).result.value
  ybLog("Testing support bundle Go helpers...")
  val goStatus = Process("bash devops/supportbundle/run_go_tests.sh", baseDirectory.value).!
  javaTests.toEither.left.foreach(incomplete => throw incomplete)
  goStatus match {
    case 0 =>
    case 2 =>
      sys.error(
        "Support bundle Go tests could not run: go is missing, a Go download failed, or the" +
          " report folders could not be cleared or created; see the log above. This is a" +
          " tooling failure, not a test failure.")
    case _ =>
      sys.error("Support bundle Go tests failed: see devops/supportbundle/*/target/test-reports")
  }
}

(Compile / compilePlatform) := {
  Def.sequential(
    buildVenv,
    (Compile / compile)
  ).value
  uIInstallDependency.value
  versionGenerate.value
  compileYbaCliBinary.value
  compileYbaMcpBinary.value
  downloadThirdPartyDeps.value
  releaseModulesLocally.value
}

clean := (clean dependsOn cleanV2ServerStubs).value

cleanPlatform := {
  clean.value
  (swagger / clean).value
  cleanOperatorConfig.value
  cleanThirdParty.value
  cleanCrd.value
  cleanVenv.value
  cleanUI.value
  cleanModules.value
  cleanV2ServerStubs.value
  cleanYbaCliBinary.value
  cleanYbaMcpBinary.value
  cleanClients.value
}

lazy val moveYbcPackageEnvName = "MOVE_YBC_PKG"
lazy val moveYbcPackage = getBoolEnvVar(moveYbcPackageEnvName)

versionGenerate := {
  val buildType = sys.env.getOrElse("BUILD_TYPE", "release")
  val status = Process("../python/yugabyte/gen_version_info.py --build-type=" + buildType + " --yba-mode=true" + " " +
    (Compile / resourceDirectory).value / "version_metadata.json").!
  ybLog("version_metadata.json Generated")
  Process("rm -f " + (Compile / resourceDirectory).value / "gen_version_info.log").!
  var downloadYbcCmd = "./download_ybc.sh -c " + (Compile / resourceDirectory).value / "ybc_version.conf" + " -i"
  if (moveYbcPackage) {
    downloadYbcCmd = downloadYbcCmd + " -s"
  }
  val status2 = Process(downloadYbcCmd, baseDirectory.value).!
  status | status2
}

lazy val ybLogTask = inputKey[Unit]("Task to log a message")
ybLogTask := {
  val msg: String = spaceDelimited("<arg>").parsed.mkString(" ")
  ybLog(msg)
}

buildVenv / fileInputs += baseDirectory.value.toGlob /
    "devops/python3_requirements*.txt"
buildVenv := {
  val venvDir: String = get_venv_dir()
  if (buildVenv.inputFileChanges.hasChanges ||
    !(baseDirectory.value / "devops" / venvDir).exists) {
    ybLog("Building virtual env...")
    Process("./bin/install_python_requirements.sh", baseDirectory.value / "devops") !
  } else {
    ybLog("buildVenv already done. Call 'cleanVenv' to force build again.")
    0
  }
}

testDependentArtifacts := {
  ybLog("Testing modules...")
  val status = Process("mvn test", baseDirectory.value / "parent-module").!
  status
}

releaseModulesLocally := {
  ybLog("Releasing modules...")
  val status = Process("mvn install -DskipTests -P releaseLocally", baseDirectory.value / "parent-module").!
  status
}

releaseModulesLocally := (releaseModulesLocally dependsOn buildVenv).value

buildDependentArtifacts / fileInputs += baseDirectory.value.toGlob /
  "node-agent/**"
buildDependentArtifacts / fileInputExcludeFilter :=
  ((path: java.nio.file.Path, attributes: FileAttributes) => {
    ".*(generated|target|third-party|build|version_metadata).*".r.pattern.matcher(path.toString).matches
   })
buildDependentArtifacts := {
  (Compile / openApiProcessServer).value
  openApiProcessClients.value
  generateCrdObjects.value
  generateOssConfig.value
  if (buildDependentArtifacts.inputFileChanges.hasChanges ||
    !(baseDirectory.value / "node-agent" / "target").exists) {
    ybLog("Building dependencies...")
    val status = Process("mvn -DskipTests install", baseDirectory.value / "parent-module").!
    status
  } else {
    ybLog("buildDependentArtifacts already done. Call 'cleanModules' to force build again.")
    0
  }
}

generateOssConfig := {
  ybLog("Generating oss config class.")
  val srcTemplatePath = (baseDirectory.value / "src/main/resources/templates/OperatorConfig.template").toPath
  val generatedFilePath = (baseDirectory.value / "src/main/java/com/yugabyte/operator/OperatorConfig.java").toPath
  val directoryPath =  (baseDirectory.value / "src/main/java/com/yugabyte/operator/").toPath

  Files.createDirectories(directoryPath)

  val regex = "###OSSMODE###".r
  val replacement = if (sys.props.getOrElse("communityOperator.enabled", false) == "true") "true" else "false"
  val source = scala.io.Source.fromFile(srcTemplatePath.toFile)
  try {
    val content = regex.replaceAllIn(source.mkString, replacement)
    Files.write(generatedFilePath, content.getBytes(StandardCharsets.UTF_8))
  } finally {
    source.close()
  }
  0 // Assuming success
}

generateCrdObjects / fileInputs += baseDirectory.value.toGlob /
    "src/main/java/com/yugabyte/yw/common/operator/resources/" / ** / "*.yaml"
// Process and compile open api files
generateCrdObjects := {
  val generatedSourcesDirectory = baseDirectory.value / "target/operatorCRD"
  if (generateCrdObjects.inputFileChanges.hasChanges ||
    !generatedSourcesDirectory.exists) {
    ybLog("Generating crd classes...")
    val command = s"mvn generate-sources -DoutputDirectory=$generatedSourcesDirectory"
    val status = Process(command, baseDirectory.value / "src/main/java/com/yugabyte/yw/common/operator/").!
    status
  } else {
    ybLog("Generated crd classes are up to date. Run 'cleanCrd' to force generate.")
    0
  }
}
Compile / unmanagedSourceDirectories += baseDirectory.value / "target/operatorCRD/"

downloadThirdPartyDeps / fileInputs += baseDirectory.value.toGlob /
  "support/thirdparty-dependencies.txt"
downloadThirdPartyDeps := {
  val downloadedMarkerPath = Paths.get("/opt/third-party/downloaded");
  if (downloadThirdPartyDeps.inputFileChanges.hasChanges || !Files.exists(downloadedMarkerPath)) {
    ybLog("Downloading third-party dependencies...")
    val status = Process("wget -Nqi thirdparty-dependencies.txt -P /opt/third-party -c", baseDirectory.value / "support").!
    Files.write(downloadedMarkerPath, "true".getBytes(StandardCharsets.UTF_8))
    status
  } else {
    ybLog("Thirdparty dependencies already downloaded. Run 'cleanThirdParty' to force download.")
    0
  }
}

devSpaceReload := {
  (Universal / packageBin).value
  Process("./devspace.sh", baseDirectory.value / "scripts") !
  val status = Process("devspace run extract-archive").!
  status
}

cleanUI := {
  ybLog("Cleaning UI...")
  val status = Process("rm -rf node_modules", baseDirectory.value / "ui").!
  status
}

cleanModules := {
  ybLog("Cleaning modules...")
  val status = Process("mvn clean", baseDirectory.value / "parent-module").!
  status
}

def get_venv_dir(): String = {
  "venv"
}

cleanVenv := {
  ybLog("Cleaning virtual env...")
  val venvDir: String = get_venv_dir()
  val status = Process("rm -rf " + venvDir, baseDirectory.value / "devops").!
  status
}

cleanOperatorConfig := {
  val filePath = baseDirectory.value / "src/main/java/com/yugabyte/operator/OperatorConfig.java"
  val file = sbt.file(filePath.toString)
  if (file.exists()) {
    sbt.IO.delete(file)
  }
}

cleanCrd := {
  ybLog("Cleaning CRD generated code...")
  val generatedSourcesDirectory = baseDirectory.value / "target/operatorCRD"
  val command = s"mvn clean -DoutputDirectory=$generatedSourcesDirectory"
  val status = Process(command, baseDirectory.value / "src/main/java/com/yugabyte/yw/common/operator/").!
  status
}

cleanThirdParty := {
  ybLog("Cleaning ThirdParty downloaded marker...")
  val filePath = "/opt/third-party/downloaded"
  val file = sbt.file(filePath)
  if (file.exists()) {
    sbt.IO.delete(file)
  }
}

lazy val cleanV2ServerStubs = taskKey[Int]("Clean v2 server stubs")
cleanV2ServerStubs := {
  ybLog("Cleaning Openapi v2 server stubs...")
  Process("rm -rf openapi", target.value) !
  val openapiDir = baseDirectory.value / "src/main/resources/openapi"
  Process("rm -f ../openapi.yaml", openapiDir) !
}

lazy val cleanClients = taskKey[Int]("Clean generated clients")
cleanClients := {
  ybLog("Cleaning generated clients...")
  val javaDir = baseDirectory.value / "client/java"
  val pythonDir = baseDirectory.value / "client/python"
  val goDir = baseDirectory.value / "client/go"
  Process("find . -depth ! -path . ! -name pom.xml -exec rm -rf {} +", javaDir / "v1") #|
      Process("find . -depth ! -path . ! -name pom.xml -exec rm -rf {} +", javaDir / "v2") #|
      Process("rm -rf v1 v2 target", pythonDir) #|
      Process("rm -rf v1 v2 target", goDir) !
}

lazy val openApiBundle = taskKey[Unit]("Running bundle on openapi spec")
openApiBundle := {
  val rc = Process("./openapi_bundle.sh", baseDirectory.value / "scripts").!
  if (rc != 0) {
    throw new RuntimeException("openapi bundle failed!!!")
  }
}

lazy val openApiFormat = taskKey[Unit]("Format openapi files")
openApiFormat / fileInputs += baseDirectory.value.toGlob /
    "src/main/resources/openapi" / ** / "[!_]*.yaml"
openApiFormat := {
  import java.nio.file.Path
  def installOpenapiFormat(): Unit = {
    ybLog(s"Install openapi-format if required")
    val rc = Process(s"./openapi_format_install.sh", baseDirectory.value / "scripts").!
    if (rc != 0) {
      throw new RuntimeException("openapi format installation failed!!!")
    }
  }
  // Format all changed fragments in a single Node process instead of spawning the openapi-format
  // CLI once per file. Node/npx startup (~1-2s) previously dominated since the formatting itself is
  // milliseconds; batching collapses hundreds of spawns into one. See scripts/openapi_format_batch.js.
  def formatFiles(files: Seq[Path]): Unit = {
    val resourcesDir = baseDirectory.value / "src/main/resources"
    val sortFile = (resourcesDir / "openapi_sort_format.json").getAbsolutePath
    val sortComponentsFile = (resourcesDir / "openapi_sort_components.json").getAbsolutePath
    val listFile = target.value / "openapi-format-files.txt"
    IO.write(listFile, files.map(_.toAbsolutePath.toString).mkString("\n"))
    ybLog(s"formatting ${files.size} openapi file(s)")
    val rc = Process(
        Seq(
          "node",
          "openapi_format_batch.js",
          sortFile,
          sortComponentsFile,
          listFile.getAbsolutePath),
        baseDirectory.value / "scripts").!
    if (rc != 0) {
      throw new RuntimeException("openapi format failed!!!")
    }
  }
  val changes = openApiFormat.inputFileChanges
  val changedFiles = (changes.created ++ changes.modified).toSeq
  installOpenapiFormat()
  if (changedFiles.nonEmpty) {
    formatFiles(changedFiles)
  }
}

lazy val openApiLint = taskKey[Unit]("Running lint on openapi spec")
openApiLint := {
  val rc = Process("./openapi_lint.sh", baseDirectory.value / "scripts").!
  if (rc != 0) {
    throw new RuntimeException("openapi lint failed!!!")
  }
}

lazy val jsOpenApiStubs = taskKey[Unit]("Generating JS Api Stubs")
jsOpenApiStubs := Def.taskDyn {
   Def.sequential(
    uIInstallDependency,
    Def.task {
      val rc = Process("npm run generateV2JSApiClient", baseDirectory.value / "ui").!
      if (rc != 0) {
        throw new RuntimeException("Generating JS Api Stubs failed")
      }
    }
   )
}.value

lazy val openApiProcessServer = taskKey[Seq[File]]("Process OpenApi files")
Compile / openApiProcessServer / fileInputs += baseDirectory.value.toGlob /
    "src/main/resources/openapi" / ** / "[!_]*.yaml"
Compile / openApiProcessServer / fileInputs += baseDirectory.value.toGlob /
    "src/main/resources/openapi_templates/server" / ** / "*.mustache"
// Process and compile open api files
Compile / openApiProcessServer := {
  if (openApiProcessServer.inputFileChanges.hasChanges ||
      !(baseDirectory.value / "src/main/resources/openapi.yaml").exists ||
      !(baseDirectory.value / "target/openapi/src").exists) {
    Def.taskDyn {
      val output = Def.sequential(
          ybLogTask.toTask(" Generating V2 server stubs..."),
          openApiFormat,
          openApiBundle,
          javaGenV2Server / openApiGenerate
        ).value
      Def.task{
        (javaGenV2Server / openApiStyleValidate).value
        openApiLint.value
        // return the list of generated java files to be managed
        output.filter(_.getName.endsWith(".java"))
      }}.value
  } else {
    ybLog("OpenApi server stubs already generated." +
        " Run 'cleanV2ServerStubs' to force regeneration.")
    Seq()
  }
}
Compile / openApiProcessServer / fileOutputs := Seq(
  target.value.toGlob / "openapi/src/main/java/" / ** / "*.java",
  baseDirectory.value.toGlob / "src/main/resources/openapi.yaml",
  baseDirectory.value.toGlob / "src/main/resources/openapi_public.yaml")
Compile / sourceGenerators += (Compile / openApiProcessServer)
Compile / unmanagedSourceDirectories += target.value / "openapi/src/main/java"

// Generate a Java v1 API client.
lazy val javagen = project.in(file("client/java"))
  .settings(
    openApiInputSpec := "src/main/resources/swagger.json",
    openApiGeneratorName := "java",
    openApiOutputDir := "client/java/v1",
    openApiGenerateModelTests := SettingDisabled,
    openApiGenerateApiTests := SettingDisabled,
    openApiValidateSpec := SettingDisabled,
    openApiConfigFile := "client/java/openapi-java-config.json",
    version := "1.0.11",
    openApiHttpUserAgent := s"yba-java-client/${version.value}",
    target := file("client/java/target/v1"),
  )

// Generate a Java v2 API client.
lazy val javaGenV2Client = project.in(file("client/java"))
  .settings(
    openApiInputSpec := "target/openapi/src/main/java/public/openapi.json",
    openApiGeneratorName := "java",
    openApiOutputDir := "client/java/v2",
    openApiGenerateModelTests := SettingDisabled,
    openApiGenerateApiTests := SettingDisabled,
    openApiValidateSpec := SettingDisabled,
    openApiConfigFile := "client/java/openapi-java-config-v2.json",
    openApiGlobalProperties += ("skipFormModel" -> "false"),
    openApiTemplateDir := (baseDirectory.value / resDir / "openapi_templates/clients/v2").absolutePath,
    version := "1.8.29",
    openApiHttpUserAgent := s"yba-java-client/${version.value}",
    target := file("client/java/target/v2"),
  )

// Compile generated java v1 and v2 clients
lazy val compileJavaGenV1Client =
  taskKey[(Int, Seq[String])]("Compile generated v1 Java client code")
compileJavaGenV1Client / fileInputs += baseDirectory.value.toGlob /
  "client/java/v1/" / ** / "*"
compileJavaGenV1Client := {
  if (compileJavaGenV1Client.inputFileChanges.hasChanges) {
    val localMavenRepo = getEnvVar(ybMvnLocalRepoEnvVarName)
    val cmdOpt = if (isDefined(localMavenRepo)) "-Dmaven.repo.local=" + localMavenRepo else ""
    runCapturingOutput(
      "mvn clean install -pl v1 -am " + cmdOpt,
      new File(baseDirectory.value + "/client/java"))
  } else {
    ybLog("OpenApi java client stubs for v1 are already generated." +
      " Run 'cleanClients' to force regeneration.")
    (0, Seq.empty[String])
  }
}

lazy val compileJavaGenV2Client =
  taskKey[(Int, Seq[String])]("Compile generated v2 Java client code")
compileJavaGenV2Client / fileInputs += baseDirectory.value.toGlob /
  "client/java/v2/" / ** / "*"
compileJavaGenV2Client := {
  if (compileJavaGenV2Client.inputFileChanges.hasChanges) {
    val localMavenRepo = getEnvVar(ybMvnLocalRepoEnvVarName)
    val cmdOpt = if (isDefined(localMavenRepo)) "-Dmaven.repo.local=" + localMavenRepo else ""
    runCapturingOutput(
      "mvn clean install -pl v2 -am " + cmdOpt,
      new File(baseDirectory.value + "/client/java"))
  } else {
    ybLog("OpenApi java client stubs for v2 are already generated." +
      " Run 'cleanClients' to force regeneration.")
    (0, Seq.empty[String])
  }
}

// Generate a Python API client.
lazy val pythongen = project.in(file("client/python"))
  .settings(
    openApiInputSpec := "src/main/resources/swagger.json",
    openApiGeneratorName := "python",
    openApiOutputDir := "client/python/v1",
    openApiGenerateModelTests := SettingDisabled,
    openApiGenerateApiTests := SettingDisabled,
    openApiValidateSpec := SettingDisabled,
    openApiConfigFile := "client/python/openapi-python-config.json",
    version := "2.7.3.0",
    openApiAdditionalProperties += ("packageVersion" -> version.value),
    openApiHttpUserAgent := s"yba-python-client/${version.value}",
    target := file("client/python/target/v1"),
  )

// Generate a Python V2 API client.
lazy val pythonGenV2Client = project.in(file("client/python"))
  .settings(
    openApiInputSpec := "target/openapi/src/main/java/public/openapi.json",
    openApiGeneratorName := "python",
    openApiOutputDir := "client/python/v2",
    openApiGenerateModelTests := SettingDisabled,
    openApiGenerateApiTests := SettingDisabled,
    openApiValidateSpec := SettingDisabled,
    openApiConfigFile := "client/python/openapi-python-config-v2.json",
    version := "2.0.0",
    openApiAdditionalProperties += ("packageVersion" -> version.value),
    openApiHttpUserAgent := s"yba-python-client/${version.value}",
    target := file("client/python/target/v2"),
  )

// Generate a Go API client.
lazy val gogen = project.in(file("client/go"))
  .settings(
    openApiInputSpec := "src/main/resources/swagger-all.json",
    openApiGeneratorName := "go",
    openApiOutputDir := "client/go/v1",
    openApiGenerateModelTests := SettingDisabled,
    openApiGenerateApiTests := SettingDisabled,
    openApiValidateSpec := SettingDisabled,
    openApiConfigFile := "client/go/openapi-go-config.json",
    version := "2.0.0",
    openApiAdditionalProperties += ("packageVersion" -> version.value),
    openApiHttpUserAgent := s"yba-go-client/${version.value}",
    openApiTemplateDir := "client/go/templates",
    target := file("client/go/target/v1"),
  )

// Generate a Go V2 API client.
lazy val goGenV2Client = project.in(file("client/go"))
  .settings(
    openApiInputSpec := "target/openapi/src/main/java/public/openapi.json",
    openApiGeneratorName := "go",
    openApiOutputDir := "client/go/v2",
    openApiGenerateModelTests := SettingDisabled,
    openApiGenerateApiTests := SettingDisabled,
    openApiValidateSpec := SettingDisabled,
    openApiConfigFile := "client/go/openapi-go-config-v2.json",
    version := "2.0.0",
    openApiAdditionalProperties += ("packageVersion" -> version.value),
    openApiHttpUserAgent := s"yba-go-client/${version.value}",
    openApiTemplateDir := "client/go/templates",
    target := file("client/go/target/v2"),
    openApiGlobalProperties += ("skipFormModel" -> "false"),
  )

// Compile generated go v1 and v2 clients
lazy val compileGoGenV1Client = taskKey[(Int, Seq[String])]("Compile generated v1 Go clients")
compileGoGenV1Client := {
  runCapturingOutput("make testv1", new File(baseDirectory.value + "/client/go/"))
}
lazy val compileGoGenV2Client = taskKey[(Int, Seq[String])]("Compile generated v2 Go clients")
compileGoGenV2Client := {
  runCapturingOutput("make testv2", new File(baseDirectory.value + "/client/go/"))
}

// Compile the YBA CLI binary
lazy val compileYbaCliBinary = taskKey[Seq[String]]("Compile YBA CLI Binary")
compileYbaCliBinary := {
  ybLog("Generating YBA CLI go binary.")
  makeGoPackage("yba-cli", "linux", baseDirectory.value) ++
    makeGoPackage("yba-cli", "darwin", baseDirectory.value)
}

compileYbaCliBinary := ((compileYbaCliBinary) dependsOn versionGenerate).value

// Compile yba-mcp, which bundles the CLI of the same commit
lazy val compileYbaMcpBinary = taskKey[Seq[String]]("Compile yba-mcp Binary")
compileYbaMcpBinary := {
  ybLog("Generating yba-mcp go binary.")
  makeGoPackage("yba-mcp", "linux", baseDirectory.value) ++
    makeGoPackage("yba-mcp", "darwin", baseDirectory.value)
}

// yba-mcp rebuilds the CLI in yba-cli/bin, so it must not run at the same time as the CLI build.
compileYbaMcpBinary := ((compileYbaMcpBinary) dependsOn compileYbaCliBinary).value

def makeGoPackage(module: String, goos: String, directory: java.io.File): Seq[String] = {
  val output = scala.collection.mutable.ListBuffer.empty[String]
  def record(line: String, isError: Boolean): Unit = output.synchronized {
    if (isError) {
      println(s"Error: $line")
    }
    output += line
  }

  val processLogger = ProcessLogger(record(_, false), record(_, true))
  val env = Seq("GOOS" -> goos)
  val process = Process("make package", new File(directory + s"/$module/"), env: _*)
  val status = process.!(processLogger)
  if (status != 0) {
    throw new RuntimeException(
      buildError(s"$module binary build for $goos", status, output.toList))
  }

  val fileListIndex = output.indexWhere(_.startsWith("Folder path for"))
  if (fileListIndex != -1) output.drop(fileListIndex + 1).toList else Seq.empty[String]
}

// Clean the YBA CLI binary
lazy val cleanYbaCliBinary = taskKey[Int]("Clean YBA CLI Binary")
cleanYbaCliBinary := {
  ybLog("Cleaning YBA CLI go binary.")

  var status = cleanGoPackage("yba-cli", "linux", baseDirectory.value)
  status = cleanGoPackage("yba-cli", "darwin", baseDirectory.value)

  status
}

lazy val cleanYbaMcpBinary = taskKey[Int]("Clean yba-mcp Binary")
cleanYbaMcpBinary := {
  ybLog("Cleaning yba-mcp go binary.")
  // make clean removes the builds of every GOOS, so one call is enough.
  cleanGoPackage("yba-mcp", "linux", baseDirectory.value)
}

def cleanGoPackage(module: String, goos: String, directory: java.io.File): Int = {
  val env = Seq("GOOS" -> goos)
  val status = Process("make clean", new File(directory + s"/$module/"), env: _*).!

  status
}

lazy val openApiProcessClients = taskKey[Unit]("Generate and compile openapi clients")
openApiProcessClients / fileInputs += baseDirectory.value.toGlob / "src/main/resources/openapi.yaml"
openApiProcessClients / fileInputs += baseDirectory.value.toGlob /
  "src/main/resources/openapi_templates/clients" / ** / "*.mustache"
openApiProcessClients := {
  if (openApiProcessClients.inputFileChanges.hasChanges |
      !(baseDirectory.value / "client/java/v2/build.sbt").exists() ||
      !(baseDirectory.value / "ui/src/v2/api").exists)
    Def.sequential(
      ybLogTask.toTask(" openapi.yaml file has changed, so regenerating clients..."),
      cleanClients,
      openApiGenClients,
      openApiCompileClients,
      jsOpenApiStubs
    ).value
  else
    ybLog("Generated Openapi clients are up to date. Run 'cleanClients' to force generation.")
}

lazy val openApiGenClients = taskKey[Unit]("Generating openapi v2 clients")
openApiGenClients := {
  (javaGenV2Client / openApiGenerate).value
  (pythonGenV2Client / openApiGenerate).value
  (goGenV2Client / openApiGenerate).value
}
openApiGenClients := openApiGenClients.dependsOn(Compile/openApiProcessServer).value

lazy val openApiCompileClients = taskKey[Unit]("Compiling openapi v2 clients")
openApiCompileClients := {
  val (javaStatus, javaOutput) = compileJavaGenV2Client.value
  if (javaStatus != 0) {
    throw new RuntimeException(
      buildError("Java v2 client compilation", javaStatus, javaOutput))
  }
  val (goStatus, goOutput) = compileGoGenV2Client.value
  if (goStatus != 0) {
    throw new RuntimeException(buildError("Go v2 client compilation", goStatus, goOutput))
  }
  // no compilation or running tests for python client
}

lazy val swaggerGenClients = taskKey[Unit]("Generating swagger v1 clients")
swaggerGenClients := {
  (javagen / openApiGenerate).value
  (pythongen / openApiGenerate).value
  (gogen / openApiGenerate).value
}

lazy val swaggerCompileClients = taskKey[Unit]("Compiling swagger v1 clients")
swaggerCompileClients := {
  val (javaStatus, javaOutput) = compileJavaGenV1Client.value
  if (javaStatus != 0) {
    throw new RuntimeException(
      buildError("Java v1 client compilation", javaStatus, javaOutput))
  }
  val (goStatus, goOutput) = compileGoGenV1Client.value
  if (goStatus != 0) {
    throw new RuntimeException(buildError("Go v1 client compilation", goStatus, goOutput))
  }
  // no compilation or running tests for python client
}

// Generate Java V2 API server stubs.
val resDir = "../../src/main/resources"
lazy val javaGenV2Server = project.in(file("target/openapi"))
  .enablePlugins(OpenApiGeneratorPlugin, OpenApiStylePlugin)
  .dependsOn(root % "compile->compile;test->test")
  .settings(commonSettings)
  .settings(
    openApiGeneratorName := "java-play-framework",
    openApiInputSpec := (baseDirectory.value / resDir / "openapi.yaml").absolutePath,
    openApiOutputDir := (baseDirectory.value / "src/main/java/").absolutePath,
    openApiConfigFile := (baseDirectory.value / resDir / "openapi-java-server-config.json").absolutePath,
    openApiTemplateDir := (baseDirectory.value / resDir / "openapi_templates/server/").absolutePath,
    openApiValidateSpec := SettingDisabled,
    openApiGenerate := (openApiGenerate dependsOn openApiCopyIgnoreFile).value,
    // style plugin configurations
    openApiStyleSpec := baseDirectory.value / resDir / "openapi.yaml",
    openApiStyleConfig := Some(baseDirectory.value / resDir / "openapi_style_validator.conf"),
    openApiGlobalProperties += ("skipFormModel" -> "false"),

    excludeDependencies += "org.yb" % "yb-client",
    excludeDependencies += "com.yugabyte" % "yba-client-v2"
  )

// copy over the ignore file manually since openApiIgnoreFileOverride does not work
lazy val openApiCopyIgnoreFile = taskKey[Unit]("Copy the openapi ignore file to target")
javaGenV2Server / openApiCopyIgnoreFile := {
  val src = (baseDirectory.value / "src/main/resources/.openapi-generator-ignore").toPath
  var tgt = (baseDirectory.value / "target/openapi/src/main/java/.openapi-generator-ignore").toPath
  ybLog("Copying " + src + " to " + tgt)
  Files.createDirectories((baseDirectory.value / "target/openapi/src/main/java/").toPath)
  Files.copy(src, tgt, java.nio.file.StandardCopyOption.REPLACE_EXISTING)
}

Universal / packageZipTarball := (Universal / packageZipTarball).dependsOn(versionGenerate, buildDependentArtifacts).value

// Being used by DevSpace tool to build an archive without building the UI
Universal / packageBin := (Universal / packageBin).dependsOn(versionGenerate, buildDependentArtifacts).value

Universal / javaOptions += "-J-XX:G1PeriodicGCInterval=120000"

// Enable viewing Java call stacks in "perf" tool
Universal / javaOptions += "-J-XX:+PreserveFramePointer"

// Disable shutdown hook of ebean to let play manage its lifecycle.
Universal / javaOptions += "-Debean.registerShutdownHook=false"

// Turn off HotSpot's Base64 encode and decode intrinsics on every CPU. The AVX-512 decode one can
// write out of bounds on malformed input (CVE-2026-114938). Base64 then runs the bounds-checked
// Java code, with the same results.
Universal / javaOptions += "-J-XX:-UseBASE64Intrinsics"

// Keep BouncyCastle off its native random source: its RDSEED reads fail on hosts where RDSEED is
// exhausted. It then seeds from getInstanceStrong(); EntropySourceConfig picks that source.
Universal / javaOptions += "-Dorg.bouncycastle.native.cpu_variant=java"

def goPackageMappings(module: String, folderPaths: Seq[String]): Seq[(File, String)] = {
  folderPaths.flatMap { folderPath =>
    val folder = file(folderPath)
    if (folder.isDirectory) {
      val targetPath = s"$module/${folder.getName}"
      val folderMappings = (folder ** "*") pair Path.rebase(folder, targetPath)
      folderMappings
    } else {
      println(s"Warning: $folderPath is not a directory and will not be included in the package.")
      Nil
    }
  }
}

Universal / mappings ++= goPackageMappings("yba-cli", compileYbaCliBinary.value)

Universal / mappings ++= goPackageMappings("yba-mcp", compileYbaMcpBinary.value)

// Copying 'support/thirdparty-dependencies.txt' into the YBA tarball at 'conf/thirdparty-dependencies.txt'.
Universal / mappings ++= {
  val tpdSourceFile = baseDirectory.value / "support" / "thirdparty-dependencies.txt"
  Seq((tpdSourceFile, "conf/thirdparty-dependencies.txt"))
}


javaAgents += "io.kamon" % "kanela-agent" % "1.0.18"

runPlatformTask := {
  (Compile / run).toTask("").value
}

/**
 * Add UI Run hook to run UI alongside with API.
 */
runPlatform := {
  val curState = state.value
  val newState = Project.extract(curState).appendWithoutSession(
    Vector(PlayKeys.playRunHooks += UIRunHook(baseDirectory.value / "ui")),
    curState
  )
  Project.extract(newState).runTask(runPlatformTask, newState)
}

// bcpkix-fips and bctls-fips depend on bcutil-fips by version range, and bcutil-fips depends on
// bc-fips by range, so a plain declaration loses to the range: a build declaring bc-fips 2.1.0
// was resolving the newest 2.1.x instead. Only an override fixes the FIPS module version.
dependencyOverrides += "org.bouncycastle" % "bc-fips" % bouncyCastleFipsVersion
dependencyOverrides += "org.bouncycastle" % "bcutil-fips" % bouncyCastleUtilFipsVersion

libraryDependencies += "org.yb" % "yb-client" % "0.8.126-SNAPSHOT"
libraryDependencies += "org.yb" % "ybc-client" % "2.2.0.4-b16"
libraryDependencies += "org.yb" % "yb-perf-advisor" % "1.0.0-b35"
libraryDependencies += "com.yugabyte.troubleshoot" % "perf-advisor-client" % "0.4.0"

libraryDependencies ++= Seq(
  "io.netty" % "netty-tcnative-boringssl-static" % "2.0.86.Final",
  "io.netty" % "netty-codec-haproxy" % "4.1.142.Final",
  "io.projectreactor.netty" % "reactor-netty-http" % "1.0.39",
  "org.slf4j" % "slf4j-ext" % "1.7.26",
)


dependencyOverrides += "org.reflections" % "reflections" % "0.10.2"
dependencyOverrides += "io.netty" % "netty-all" % "4.1.142.Final"
dependencyOverrides += "io.netty" % "netty-codec-http" % "4.1.142.Final"
dependencyOverrides += "io.netty" % "netty-codec-http2" % "4.1.142.Final"
// netty-all does not force these core modules, so they stay at the next-highest
// requested version (4.1.130) and must be pinned explicitly to reach 4.1.142.
dependencyOverrides += "io.netty" % "netty-buffer" % "4.1.142.Final"
dependencyOverrides += "io.netty" % "netty-codec" % "4.1.142.Final"
dependencyOverrides += "io.netty" % "netty-common" % "4.1.142.Final"
dependencyOverrides += "io.netty" % "netty-handler" % "4.1.142.Final"
dependencyOverrides += "io.netty" % "netty-transport" % "4.1.142.Final"
dependencyOverrides += "io.netty" % "netty-transport-sctp" % "4.1.142.Final"

// ASM comes in transitively at mixed versions (9.2 and 9.7.1); 9.11 fixes CVE-2026-110257 and
// the related class-file parsing CVEs.
val asmVersion = "9.11.1"
dependencyOverrides ++= Seq("asm", "asm-analysis", "asm-commons", "asm-tree", "asm-util").map(
  "org.ow2.asm" % _ % asmVersion)

// Play pulls the at.yawk fork of lz4-java transitively; pinned for CVE-2026-59949,
// CVE-2026-106451 and GHSA-48mj-8f7c-7qfm.
dependencyOverrides += "at.yawk.lz4" % "lz4-java" % "1.12.1"

// Google Cloud libraries pull Guava and the OpenTelemetry API/SDK transitively. The OpenTelemetry
// core modules are released in lockstep and must stay on one version.
dependencyOverrides += "com.google.guava" % "guava" % "33.7.2-jre"
val openTelemetryVersion = "1.67.0"
dependencyOverrides ++= Seq(
  "io.opentelemetry" % "opentelemetry-api",
  "io.opentelemetry" % "opentelemetry-context",
  "io.opentelemetry" % "opentelemetry-common",
  "io.opentelemetry" % "opentelemetry-sdk",
  "io.opentelemetry" % "opentelemetry-sdk-common",
  "io.opentelemetry" % "opentelemetry-sdk-trace",
  "io.opentelemetry" % "opentelemetry-sdk-metrics",
  "io.opentelemetry" % "opentelemetry-sdk-logs",
  "io.opentelemetry" % "opentelemetry-sdk-extension-autoconfigure-spi",
).map(_ % openTelemetryVersion)

// pac4j 6 pulls spring-core 6.x, but Play forms and spring-security use Spring 5.3 modules.
// pac4j only needs the core.io resources, which 5.3 has.
dependencyOverrides += "org.springframework" % "spring-core" % "5.3.39"
dependencyOverrides += "org.springframework" % "spring-jcl" % "5.3.39"

// cron-utils pulls org.glassfish:javax.el 3.0.0 (CVE-2021-28170), which has no fixed release.
// The fix shipped as org.glassfish:jakarta.el 3.0.4, which keeps the javax.el package.
// Hibernate Validator needs an EL implementation at runtime, so swap the artifact.
excludeDependencies += "org.glassfish" % "javax.el"
libraryDependencies += "org.glassfish" % "jakarta.el" % "3.0.4"

dependencyOverrides += "junit" % "junit" % "4.13.2" % Test

// Following library versions for jersey, jakarta glassfish, jakarta ws.rs and
// jackson-module-jaxb-annotations are needed by the openapi java client, which is not
// compatible with newer versions. So fixing these to older versions.
val jerseyVersion = "2.41"
dependencyOverrides += "org.glassfish.jersey.connectors" % "jersey-apache-connector" % jerseyVersion % Test
dependencyOverrides += "org.glassfish.jersey.core" % "jersey-client" % jerseyVersion % Test
dependencyOverrides += "org.glassfish.jersey.core" % "jersey-common" % jerseyVersion % Test
dependencyOverrides += "org.glassfish.jersey.ext" % "jersey-entity-filtering" % jerseyVersion % Test
dependencyOverrides += "org.glassfish.jersey.inject" % "jersey-hk2" % jerseyVersion % Test
dependencyOverrides += "org.glassfish.jersey.media" % "jersey-media-json-jackson" % jerseyVersion % Test
dependencyOverrides += "org.glassfish.jersey.media" % "jersey-media-multipart" % jerseyVersion % Test

val hk2Version = "2.6.1"
dependencyOverrides += "org.glassfish.hk2.external" % "aopalliance-repackaged" % hk2Version % Test
dependencyOverrides += "org.glassfish.hk2.external" % "javax.inject" % hk2Version % Test
dependencyOverrides += "org.glassfish.hk2" % "hk2-api" % hk2Version % Test
dependencyOverrides += "org.glassfish.hk2" % "hk2-locator" % hk2Version % Test
dependencyOverrides += "org.glassfish.hk2" % "hk2-utils" % hk2Version % Test

dependencyOverrides += "jakarta.annotation" % "jakarta.annotation-api" % "1.3.5" % Test
dependencyOverrides += "jakarta.ws.rs" % "jakarta.ws.rs-api" % "2.1.6" % Test
dependencyOverrides += "com.fasterxml.jackson.module" % "jackson-module-jaxb-annotations" % "2.10.1" % Test

val pekkoVersion         = "1.1.5"

val pekkoLibs = Seq(
  "org.apache.pekko" %% "pekko-actor-typed",
  "org.apache.pekko" %% "pekko-actor",
  "org.apache.pekko" %% "pekko-protobuf-v3",
  "org.apache.pekko" %% "pekko-serialization-jackson",
  "org.apache.pekko" %% "pekko-slf4j",
  "org.apache.pekko" %% "pekko-stream",
)

val pekkoOverrides = pekkoLibs.map(_ % pekkoVersion)

dependencyOverrides ++= pekkoOverrides

val jacksonVersion         = "2.22.4"
// jackson-annotations dropped the patch component from 2.20 onward: it publishes 2.20, 2.21,
// 2.22, so it cannot follow jacksonVersion.
val jacksonAnnotationsVersion = "2.22"

val jacksonLibs = Seq(
  "com.fasterxml.jackson.core"       % "jackson-core",
  "com.fasterxml.jackson.core"       % "jackson-databind",
  "com.fasterxml.jackson.datatype"   % "jackson-datatype-jdk8",
  "com.fasterxml.jackson.datatype"   % "jackson-datatype-jsr310",
  "com.fasterxml.jackson.dataformat" % "jackson-dataformat-cbor",
  "com.fasterxml.jackson.dataformat" % "jackson-dataformat-xml",
  "com.fasterxml.jackson.dataformat" % "jackson-dataformat-yaml",
  "com.fasterxml.jackson.dataformat" % "jackson-dataformat-toml",
  "com.fasterxml.jackson.module"     % "jackson-module-parameter-names",
  "com.fasterxml.jackson.module"     %% "jackson-module-scala",
)

val jacksonOverrides = jacksonLibs.map(_ % jacksonVersion) :+
  ("com.fasterxml.jackson.core" % "jackson-annotations" % jacksonAnnotationsVersion)

dependencyOverrides ++= jacksonOverrides

excludeDependencies += "org.eclipse.jetty" % "jetty-io"
excludeDependencies += "org.eclipse.jetty" % "jetty-server"
excludeDependencies += "commons-collections" % "commons-collections"
excludeDependencies += "org.bouncycastle" % "bcpkix-jdk15on"
excludeDependencies += "org.bouncycastle" % "bcprov-jdk15on"
excludeDependencies += "org.bouncycastle" % "bcpkix-jdk18on"
excludeDependencies += "org.bouncycastle" % "bcprov-jdk18on"
excludeDependencies += "org.lz4" % "lz4-java"

Global / concurrentRestrictions := Seq(Tags.limitAll(16))

val testParallelForks = SettingKey[Int]("testParallelForks",
  "Number of parallel forked JVMs, running tests")
// Include some CPU headroom in the divisor.
// Max depends on the IP range.
// Also bound by the physical memory: a local provider fork takes ~4GB (3GB heap plus the processes
// of its universe), and running more forks than the memory fits makes the OOM killer and the
// thrashing without swap fail tests at random.
val testForkMemoryGb = 6
def defaultTestParallelForks: Int = {
  val memoryGb = java.lang.management.ManagementFactory.getOperatingSystemMXBean
    .asInstanceOf[com.sun.management.OperatingSystemMXBean]
    .getTotalMemorySize / (1L << 30)
  val cpuForks = (java.lang.Runtime.getRuntime.availableProcessors().toDouble / 1.5).toInt
  math.min(7, math.max(1, math.min(cpuForks, (memoryGb / testForkMemoryGb).toInt)))
}
testParallelForks := defaultTestParallelForks
val testShardSize = SettingKey[Int]("testShardSize",
  "Number of test classes, executed by each forked JVM")
testShardSize := 30

val testLocalShardSize = SettingKey[Int]("testLocalShardSize",
  "Number of local test classes, executed by each forked JVM")
testLocalShardSize := 1

val testLocalIpRangeStart = SettingKey[Int]("testLocalIpRangeStart",
  "First loopback IP index for local provider tests (127.0.x.y encoding)")
testLocalIpRangeStart := 2

val testLocalIpRangeSize = SettingKey[Int]("testLocalIpRangeSize",
  "Number of loopback IP indices allocated per forked local test JVM group")
testLocalIpRangeSize := 35

Global / concurrentRestrictions += Tags.limit(Tags.ForkedTestGroup, testParallelForks.value)

def partitionTests(tests: Seq[TestDefinition], shardSize: Int, extraJvmOptions: Seq[String]) =
  tests.sortWith(_.name.hashCode() < _.name.hashCode()).grouped(shardSize).zipWithIndex map {
    case (tests, index) =>
      val options = ForkOptions().withRunJVMOptions(Vector(
        "-Xmx2g", "-XX:MaxMetaspaceSize=600m", "-XX:MetaspaceSize=200m",
        "-Dconfig.resource=application.test.conf"
      ) ++ extraJvmOptions)
      Group("testGroup" + index, tests, SubProcess(options))
  } toSeq

// Per-class wall-clock weights (seconds), from a full 7-fork run on a 16-core/32-thread box where
// the machine was no longer saturated (average load 8 of 32), so they are close to the intrinsic
// cost. Used only to order forks longest-first (LPT); unknown classes get a mid default so new
// tests still schedule fine. Re-profile periodically and refresh when the suite shape changes.
val localTestDurationWeight: Map[String, Int] = Map(
  "EditUniverseLocalTest" -> 2282,
  "SoftwareUpgradeLocalTest" -> 2146,
  "DRDbScopedLocalTest" -> 1768,
  "GFlagsUpgradeLocalTest" -> 1704,
  "SoftwareUpgradeRetryPg15LocalTest" -> 1683,
  "SoftwareUpgradeRetryLocalTest" -> 1470,
  "DRDbScopedSwitchoverLocalTest" -> 1275,
  "NodeOperationsLocalTest" -> 1257,
  "XClusterLocalTest" -> 1099,
  "BackupLocalTest" -> 734,
  "ConfigureDBApiLocalTest" -> 316,
  "DRLocalTest" -> 302,
  "AutoMasterFailoverLocalTest" -> 275,
  "CertRotationLocalTest" -> 170,
  "TLSToggleTest" -> 71,
  "UpdateConsistencyLocalTest" -> 62,
  "RetryableLocalTests" -> 1
)

def localTestWeight(name: String): Int = {
  val simple = name.substring(name.lastIndexOf('.') + 1)
  localTestDurationWeight.getOrElse(simple, 500)
}

def partitionLocalTests(
    tests: Seq[TestDefinition],
    shardSize: Int,
    ipRangeStart: Int,
    ipRangeSize: Int,
    extraJvmOptions: Seq[String]) = {
  // Longest-first so the concurrent-fork limit fills with the heaviest work up front (LPT),
  // instead of hashCode order which previously paired the two slowest classes onto one JVM.
  val ordered = tests.sortBy(t => -localTestWeight(t.name))
  ordered.grouped(shardSize).zipWithIndex.map {
    case (groupTests, index) =>
      val rangeStart = ipRangeStart + index * ipRangeSize
      val rangeEnd = rangeStart + ipRangeSize
      val options = ForkOptions().withRunJVMOptions(Vector(
        "-Xmx3g", "-XX:MaxMetaspaceSize=600m", "-XX:MetaspaceSize=200m",
        "-Dconfig.resource=application.test.conf",
        s"-Dyb.local.test.ipRangeStart=$rangeStart",
        s"-Dyb.local.test.ipRangeEnd=$rangeEnd"
      ) ++ extraJvmOptions)
      Group("testGroup" + index, groupTests, SubProcess(options))
  }.toSeq
}

// Path of the file describing the single shared embedded postgres started for the whole run (see
// SharedEmbeddedPostgres / TestPostgres). Handed to every forked test JVM via a system property.
def sharedPgConfPath(base: File): String =
  (base / "shared-embedded-pg.properties").getAbsolutePath

// The shared-server optimization (one embedded postgres + one migration for the whole run, cloned
// per fork) is on by default. Set YB_SHARED_PG=false to fall back to the old per-fork embedded
// postgres (each fork starts its own server and migrates it) - useful for debugging or A/B timing.
val sharedPgEnabled: Boolean = sys.env.getOrElse("YB_SHARED_PG", "true").toBoolean

// JVM options handed to every fork so it can find the shared server; empty when disabled so forks
// transparently use the embedded fallback.
def sharedPgJvmOpts(base: File): Seq[String] =
  if (sharedPgEnabled) Seq(s"-Dyb.test.sharedPgConf=${sharedPgConfPath(base)}") else Seq.empty

// Starts / stops the one shared embedded postgres in the (long-lived) sbt JVM around a test task.
// The test classpath (which carries the compiled test classes + zonky) is captured at the call
// site because the ClassLoader sbt passes to forked Setup/Cleanup lacks the test classes.
def startSharedPg(classpath: Seq[File], confPath: String): Tests.Setup =
  Tests.Setup(() => SharedPgControl.start(classpath, confPath))

def stopSharedPg(confPath: String): Tests.Cleanup =
  Tests.Cleanup(() => SharedPgControl.stop(confPath))

Test / parallelExecution := true
Test / fork := true
Test / testGrouping := partitionTests(
  (Test / definedTests).value
    .filter(t => !localTestSuiteFilter(t.name)),
  testShardSize.value,
  sharedPgJvmOpts(target.value)
)

// Where local provider test forks keep the logs of failed tests (the YBA log of the fork and the
// DB/YB-Controller logs of the failed test's universe), so that CI can archive them.
def localTestLogDirJvmOpts(base: File): Seq[String] =
  Seq(s"-Dyb.local.test.logDir=${(base / "local-test-logs").getAbsolutePath}")

// Add local tests only grouping to avoid multiple local tests falling into one bucket.
TestLocalProviderSuite / parallelExecution := true
TestLocalProviderSuite / testGrouping := partitionLocalTests(
  (TestLocalProviderSuite / definedTests).value
    .filter(t => localTestSuiteFilter(t.name)),
  testLocalShardSize.value,
  testLocalIpRangeStart.value,
  testLocalIpRangeSize.value,
  sharedPgJvmOpts(target.value) ++ localTestLogDirJvmOpts(target.value)
)

// Start one embedded postgres for the whole test run (shared by every fork) and stop it after.
// TestQuickSuite/TestRetrySuite reuse Test's (delegated) testGrouping, so their forks receive the
// same -Dyb.test.sharedPgConf; each suite still needs its own Setup/Cleanup because their
// testOptions are set with ":=" and do not inherit Test's. Those three suites therefore get theirs
// further down, *after* the ":=" that would otherwise discard it.
Test / testOptions ++=
  (if (sharedPgEnabled)
     Seq(
       startSharedPg((Test / fullClasspath).value.map(_.data), sharedPgConfPath(target.value)),
       stopSharedPg(sharedPgConfPath(target.value)))
   else Seq.empty)

Test / javaOptions += "-Dconfig.resource=application.test.conf"
testOptions += Tests.Argument(TestFrameworks.JUnit, "-v", "-q", "-a")
testOptions += Tests.Filter(s =>
  !s.contains("com.yugabyte.yw.commissioner.tasks.local")
)

lazy val testLocal = inputKey[Unit]("Runs local provider tests")
lazy val testFast = inputKey[Unit]("Runs quick tests")
lazy val testUpgradeRetry = inputKey[Unit]("Runs retry tests")

def localTestSuiteFilter(name: String): Boolean = (name startsWith "com.yugabyte.yw.commissioner.tasks.local")
def quickTestSuiteFilter(name: String): Boolean =
  !(name.startsWith("com.yugabyte.yw.commissioner.tasks.local") ||
    name.startsWith("com.yugabyte.yw.commissioner.tasks.upgrade"))
def upgradeRetryTestSuiteFilter(name: String): Boolean = (name startsWith "com.yugabyte.yw.commissioner.tasks.upgrade")

TestLocalProviderSuite / javaOptions += "-Dconfig.resource=application.test.conf"
TestLocalProviderSuite / testOptions := Seq(Tests.Filter(localTestSuiteFilter))
TestLocalProviderSuite / testOptions += Tests.Argument(TestFrameworks.JUnit, "-v", "-q", "-a")
TestLocalProviderSuite / testOptions ++=
  (if (sharedPgEnabled)
     Seq(
       startSharedPg(
         (TestLocalProviderSuite / fullClasspath).value.map(_.data),
         sharedPgConfPath(target.value)),
       stopSharedPg(sharedPgConfPath(target.value)))
   else Seq.empty)
testLocal := (TestLocalProviderSuite / test).value

TestQuickSuite / javaOptions += "-Dconfig.resource=application.test.conf"
TestQuickSuite / testOptions := Seq(Tests.Filter(quickTestSuiteFilter))
TestQuickSuite / testOptions += Tests.Argument(TestFrameworks.JUnit, "-v", "-q", "-a")
TestQuickSuite / testOptions ++=
  (if (sharedPgEnabled)
     Seq(
       startSharedPg((TestQuickSuite / fullClasspath).value.map(_.data), sharedPgConfPath(target.value)),
       stopSharedPg(sharedPgConfPath(target.value)))
   else Seq.empty)
testFast := (TestQuickSuite / test).value

TestRetrySuite / javaOptions += "-Dconfig.resource=application.test.conf"
TestRetrySuite / testOptions := Seq(Tests.Filter(upgradeRetryTestSuiteFilter))
TestRetrySuite / testOptions += Tests.Argument(TestFrameworks.JUnit, "-v", "-q", "-a")
TestRetrySuite / testOptions ++=
  (if (sharedPgEnabled)
     Seq(
       startSharedPg((TestRetrySuite / fullClasspath).value.map(_.data), sharedPgConfPath(target.value)),
       stopSharedPg(sharedPgConfPath(target.value)))
   else Seq.empty)
testUpgradeRetry := (TestRetrySuite / test).value

// Skip packaging javadoc for now
Compile / doc / sources := Seq()
Compile / doc / publishArtifact.withRank(KeyRanks.Invisible) := false

topLevelDirectory := None

// Skip auto-recompile of code in dev mode if AUTO_RELOAD=false
lazy val autoReload = getBoolEnvVar("AUTO_RELOAD")
playMonitoredFiles := { if (autoReload) playMonitoredFiles.value: @sbtUnchecked else Seq() }

consoleSetting := {
  object PlayConsoleInteractionModeNew extends PlayInteractionMode {
    private def withConsoleReader[T](f: ConsoleReader => T): T = {
      val consoleReader = new ConsoleReader
      try f(consoleReader)
      finally consoleReader.close()
    }
    private def waitForKey(): Unit = {
      withConsoleReader { consoleReader =>
        def waitEOF(): Unit = {
          consoleReader.readCharacter() match {
            case 4 | -1 =>
            // Note: we have to listen to -1 for jline2, for some reason...
            // STOP on Ctrl-D, EOF.
            case 11 =>
              consoleReader.clearScreen(); waitEOF()
            case 10 | 13 =>
              println(); waitEOF()
            case _ => waitEOF()
          }
        }
        doWithoutEcho(waitEOF())
      }
    }
    def doWithoutEcho(f: => Unit): Unit = {
      withConsoleReader { consoleReader =>
        val terminal = consoleReader.getTerminal
        terminal.setEchoEnabled(false)
        try f
        finally terminal.restore()
      }
    }
    override def waitForCancel(): Unit = waitForKey()

    override def toString = "Console Interaction Mode"
  }

  PlayConsoleInteractionModeNew
}

playInteractionMode := consoleSetting.value

val swaggerGen: TaskKey[Unit] = taskKey[Unit](
  "generate swagger.json"
)

val swaggerGenTest: TaskKey[Unit] = taskKey[Unit](
  "test generate swagger.json"
)

lazy val swagger = project
  .dependsOn(root % "compile->compile;test->test")
  .settings(commonSettings)
  .settings(
    Test / fork := true,
    Test / javaOptions += "-Dconfig.resource=application.test.conf",
    testOptions += Tests.Argument(TestFrameworks.JUnit, "-v", "-q", "-a"),
    libraryDependencies ++= Seq(
      "com.github.dwickern" %% "swagger-play3.0" % "4.0.0"
    ),

    dependencyOverrides ++= pekkoOverrides,
    dependencyOverrides ++= jacksonOverrides,
    dependencyOverrides += "org.scala-lang.modules" %% "scala-xml" % "2.1.0",

    excludeDependencies += "org.bouncycastle" % "bcpkix-jdk15on",
    excludeDependencies += "org.bouncycastle" % "bcprov-jdk15on",
    excludeDependencies += "org.bouncycastle" % "bcpkix-jdk18on",
    excludeDependencies += "org.bouncycastle" % "bcprov-jdk18on",

    // This is for Idea import - because otherwise it's not using any custom resolvers
    // For regular SBT build externalResolvers list is used.
    resolvers ++= validateResolver(mavenCacheServerResolver, mavenCacheServerResolverDescription),
    resolvers ++= validateResolver(ybLocalResolver, ybLocalResolverDescription),
    resolvers ++= validateResolver(ybClientSnapshotResolver, ybClientSnapshotResolverDescription),
    resolvers ++= validateResolver(ybPublicSnapshotResolver, ybPublicSnapshotResolverDescription),

    swaggerGen := Def.taskDyn {
      // Consider generating this only in managedResources
      val swaggerJson = (root / Compile / resourceDirectory).value / "swagger.json"
      val swaggerStrictJson = (root / Compile / resourceDirectory).value / "swagger-strict.json"
      val swaggerAllJson = (root / Compile / resourceDirectory).value / "swagger-all.json"
      Def.sequential(
        (Test / runMain )
          .toTask(s" com.yugabyte.yw.controllers.SwaggerGenTest $swaggerJson"),
        // swagger-strict.json excludes deprecated apis
        // For ex use '--exclude_deprecated 2.15.0.0' to drop APIs deprecated before a version
        // or use '--exclude_deprecated 24m' to drop APIs deprecated before 2 years
        // or use '--exclude_deprecated 2020-12-21' (YYYY-MM-DD format) to drop since date
        // or use '--exclude_deprecated all' to drop all deprecated APIs
        (Test / runMain )
          .toTask(s" com.yugabyte.yw.controllers.SwaggerGenTest $swaggerStrictJson --exclude_deprecated all"),
        (Test / runMain )
          .toTask(s" com.yugabyte.yw.controllers.SwaggerGenTest $swaggerAllJson --exclude_internal none")
      )
    }.value,

    swaggerGenTest := {
        (root / Test / testOnly).toTask(s" com.yugabyte.yw.controllers.YbaApiTest").value
        (Test / testOnly).toTask(s" com.yugabyte.yw.controllers.SwaggerGenTest").value
    }
  )

Test / test := (Test / test).dependsOn(swagger / Test / test).value

commands += Command.command("swaggerGen") { state =>
  "swagger/swaggerGen" ::
  "swagger/swaggerGenTest" ::
  "swaggerGenClients" ::
  "swaggerCompileClients" ::
  "openApiGenClients" ::
  "openApiCompileClients" ::
  state
}

val grafanaGen: TaskKey[Unit] = taskKey[Unit](
  "generate dashboard.json"
)

grafanaGen := Def.taskDyn {
  val file = (Compile / resourceDirectory).value / "metric" / "Dashboard.json"
  Def.sequential(
    (Test / runMain)
      .toTask(s" com.yugabyte.yw.controllers.GrafanaGenTest $file")
  )
}.value

/**
  * UI Build Tasks like clean node modules, npm install and npm run build
  */

// Execute `npm ci` command to install all node module dependencies. Return 0 if success.
def runNpmInstall(implicit dir: File): Int =
{
  val installScript = dir / "npm-install.sh"
  if (!installScript.exists()) {
    throw new Exception(s"npm-install.sh not found at ${installScript}")
  }
  Process(Seq("bash", installScript.getAbsolutePath), dir).!
}

// Execute `npm run build` command to build the production build of the UI code. Return 0 if success.
def runNpmBuild(implicit dir: File): Int = {
  val buildScript = dir / "npm-build.sh"
  if (!buildScript.exists()) {
    throw new Exception(s"npm-build.sh not found at ${buildScript}")
  }
  Process(Seq("bash", buildScript.getAbsolutePath), dir).!
}

lazy val uIInstallDependency = taskKey[Unit]("Install NPM dependencies")
lazy val uIBuild = taskKey[Unit]("Build production version of UI code.")

uIInstallDependency / fileInputs += baseDirectory.value.toGlob /
  "ui/**"
uIInstallDependency / fileInputExcludeFilter :=
  ((path: java.nio.file.Path, attributes: FileAttributes) => {
    ".*(node_modules).*".r.pattern.matcher(path.toString).matches
  })
uIInstallDependency := {
  if (uIInstallDependency.inputFileChanges.hasChanges ||
    !(baseDirectory.value / "ui/node_modules").exists) {
    ybLog("Installing UI dependencies.")
    implicit val uiSource = baseDirectory.value / "ui"
    if (runNpmInstall != 0) throw new Exception("npm install failed")
  } else {
    ybLog("UI dependencies are up to date. Run 'cleanUI' to force rebuild.")
  }
}
uIBuild := {
  implicit val uiSource = baseDirectory.value / "ui"
  if (runNpmBuild != 0) throw new Exception("UI Build crashed.")
}

uIBuild := (uIBuild dependsOn (buildDependentArtifacts)).value

/**
 *  Make SBT packaging depend on the UI build hook.
 */
Universal / packageZipTarball := (Universal / packageZipTarball).dependsOn(uIBuild).value

addCommandAlias("api", "cleanV2ServerStubs;openApiProcessServer;compile")
