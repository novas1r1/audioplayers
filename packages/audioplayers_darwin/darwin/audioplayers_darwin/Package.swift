// swift-tools-version: 5.9
// The swift-tools-version declares the minimum version of Swift required to build this package.

import PackageDescription

let package = Package(
  name: "audioplayers_darwin",
  platforms: [
    .iOS("13.0"),
    .macOS("10.15"),
  ],
  products: [
    .library(name: "audioplayers-darwin", targets: ["audioplayers_darwin"])
  ],
  dependencies: [],
  targets: [
    // Objective-C++ bridge over the header-only Signalsmith Stretch library:
    // independent pitch shifting for the AVPlayer tap (SignalsmithProcessor)
    // and the AVAudioEngine stretch backend (SignalsmithStreamCore over the
    // pure C++ SignalsmithStreamEngine.hpp). Kept in its own target because
    // SwiftPM does not allow Swift and Objective-C++ in a single target; the
    // CocoaPods build compiles the same sources into the one plugin module.
    .target(
      name: "SignalsmithBridge",
      exclude: [
        "vendor/signalsmith-stretch/LICENSE.txt",
        "vendor/signalsmith-linear/LICENSE.txt",
      ],
      publicHeadersPath: "include",
      cxxSettings: [
        // Resolves `signalsmith-stretch/…` and (transitively)
        // `signalsmith-linear/…` to the vendored headers.
        .headerSearchPath("vendor")
      ],
      linkerSettings: [
        .linkedFramework("AVFoundation"),
        .linkedFramework("AudioToolbox"),
      ]
    ),
    .target(
      name: "audioplayers_darwin",
      dependencies: ["SignalsmithBridge"],
      resources: [
        // TODO: If your plugin requires a privacy manifest
        // (e.g. if it uses any required reason APIs), update the PrivacyInfo.xcprivacy file
        // to describe your plugin's privacy impact, and then uncomment this line.
        // For more information, see:
        // https://developer.apple.com/documentation/bundleresources/privacy_manifest_files
        // .process("PrivacyInfo.xcprivacy"),

        // TODO: If you have other resources that need to be bundled with your plugin, refer to
        // the following instructions to add them:
        // https://developer.apple.com/documentation/xcode/bundling-resources-with-a-swift-package
      ]
    ),
    // Tests cover the pure click-track DSP (ClickGrid/ClickSynth) and run
    // via plain `swift test` — the Flutter-dependent sources are compiled
    // out on a bare Mac by their canImport(Flutter) guards.
    .testTarget(
      name: "audioplayers_darwinTests",
      dependencies: ["audioplayers_darwin"]
    ),
  ],
  cxxLanguageStandard: .cxx17
)
