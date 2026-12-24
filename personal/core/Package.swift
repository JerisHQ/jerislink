// swift-tools-version: 6.0
import PackageDescription

// The shared core for the Mac viewer. CJerisLinkCore is the plain C facade
// (Sources/CJerisLinkCore/include/jerislink_core.h) over the C++ core in
// this directory; Swift imports the facade, so no Swift module needs C++
// interop. The C++ headers stay where the Windows viewer and host build them
// with CMake (CMakeLists.txt here, ../windows-client, ../windows-host); the
// facade reaches them with relative includes inside this package.
//
// The Mac viewer's package (../mac-host) is to use this one through
// .package(path: "../core").
let package = Package(
    name: "JerisLinkCore",
    platforms: [
        .macOS(.v14)
    ],
    products: [
        .library(name: "CJerisLinkCore", targets: ["CJerisLinkCore"])
    ],
    targets: [
        .target(
            name: "CJerisLinkCore",
            path: "Sources/CJerisLinkCore",
            publicHeadersPath: "include",
            linkerSettings: [
                // CFStringNormalize (text_compat.hpp). CommonCrypto and the
                // sockets are in libSystem.
                .linkedFramework("CoreFoundation")
            ]
        ),
        // The facade through the Swift import, against the shared vectors
        // (../protocol/auth_vectors.json).
        .testTarget(
            name: "CJerisLinkCoreTests",
            dependencies: ["CJerisLinkCore"],
            path: "Tests/CJerisLinkCoreTests"
        ),
    ],
    cxxLanguageStandard: .cxx20
)
