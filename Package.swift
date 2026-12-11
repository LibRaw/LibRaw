// swift-tools-version:5.9
import PackageDescription

// Source-based SwiftPM wrapper around the upstream LibRaw tree.
// The C/C++ sources are compiled by SwiftPM for every platform (macOS / iOS / simulator).
let package = Package(
    name: "LibRaw",
    platforms: [.macOS(.v12), .iOS(.v15)],
    products: [
        .library(name: "LibRaw", targets: ["LibRaw"])
    ],
    targets: [
        .target(
            name: "LibRaw",
            path: ".",
            exclude: [
                // Placeholder files for optional (paid) packs, not part of the open source build
                "src/postprocessing/postprocessing_ph.cpp",
                "src/preprocessing/preprocessing_ph.cpp",
                "src/write/write_ph.cpp",
                "src/Makefile",
                // Upstream non-library content
                "bin", "buildfiles", "doc", "internal", "GoPro",
                "lib", "libraw", "m4", "object", "RawSpeed", "RawSpeed3", "samples"
            ],
            sources: ["src"],
            publicHeadersPath: "include",
            cxxSettings: [
                .headerSearchPath("."),
            ]
        )
    ],
    cxxLanguageStandard: .cxx17
)
