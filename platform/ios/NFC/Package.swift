// swift-tools-version: 5.9

import PackageDescription

let package = Package(
    name: "NFC",
    platforms: [
        .iOS(.v15),
    ],
    products: [
        .library(
            name: "NFC",
            type: .dynamic,
            targets: ["NFC"]
        ),
    ],
    targets: [
        .target(name: "NFC"),
    ]
)
