// swift-tools-version: 5.9

import PackageDescription

let package = Package(
    name: "SystemStatus",
    platforms: [
        .iOS(.v15),
    ],
    products: [
        .library(
            name: "SystemStatus",
            targets: ["SystemStatus"]
        ),
    ],
    targets: [
        .target(name: "SystemStatus"),
    ]
)
