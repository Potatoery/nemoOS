//===----------------------------------------------------------------------===//
//
// This source file is part of the nemoOS open source project
//
// Copyright (c) 2026 Jeongcheol, Kim
// Licensed under the Apache License, Version 2.0
//
// See LICENSE for license information
// SPDX-License-Identifier: Apache-2.0
//
//===----------------------------------------------------------------------===//

// swift-tools-version: 6.0
import Foundation
import PackageDescription

var cSettingsList: [CSetting] = [
    .headerSearchPath("../../include")
]

// Linux's symbol tables, generated from the image they are linked into
// (Makefile).
let kallsyms = ProcessInfo.processInfo.environment["NEMO_KALLSYMS"] ?? "build/kallsyms.o"

// The Linux source tree whose .cps build is linked in (Makefile).
let linuxTree = ProcessInfo.processInfo.environment["NEMO_LINUX"] ?? "linux"

// Support's headers include the offsets generated from Linux's build
// (include/generated), which the Swift side imports them with too.
var swiftSettingsList: [SwiftSetting] = [
    .enableExperimentalFeature("Embedded"),
    .unsafeFlags(["-Xcc", "-I\(Context.packageDirectory)/include"])
]
if ProcessInfo.processInfo.environment["TEST"] != nil {
    swiftSettingsList.append(.define("TEST_BUILD"))
}

// Dynamic Targets List definition for secure separation between host tools and bare-metal targets
var targetsList: [Target] = [
    Target.executableTarget(
        name: "nemoOS",
        dependencies: [
            "Support"
        ],
        path: "src/Application",
        sources: [
            "Kernel.swift",
            "Drivers/CharacterDevice.swift",
            "Drivers/PL011UART.swift"
        ],
        swiftSettings: swiftSettingsList,
        linkerSettings: [
            .unsafeFlags([
                "-Xlinker", "--whole-archive",
                "-Xlinker", "\(linuxTree)/.cps/vmlinux.o",
                "-Xlinker", "--no-whole-archive",
                // The kernel's symbol table for loadable modules, which
                // modpost generates from vmlinux.o.
                "-Xlinker", "\(linuxTree)/.cps/.vmlinux.export.o",
                // Linux's symbol tables, generated from this image (Makefile,
                // scripts/kernel/gen_kallsyms.sh).
                "-Xlinker", kallsyms,
            ])
        ]
    ),
    Target.target(
        name: "Support",
        path: "src/Support",
        // alpine_init.c is /init, a user program built by
        // scripts/image/stage_initramfs_extras.sh; compiled into the kernel image its
        // _start collided with boot.S's.
        exclude: ["alpine_init.c"],
        // The FP/SIMD registers belong to user tasks, as in Linux's own
        // kernel code: the compiler must not use them for Support's C. A
        // task that returns to EL0 straight from its trap keeps what Linux
        // restored in them (el0.c nemo_el0_resume). boot.S says where it
        // saves and loads them explicitly (.arch_extension).
        cSettings: cSettingsList + [.unsafeFlags(["-mgeneral-regs-only"])]
    )
]

let package = Package(
    name: "nemoOS",
    platforms: [
        .macOS(.v13)
    ],
    products: [
        .executable(name: "nemoOS", targets: ["nemoOS"])
    ],
    targets: targetsList
)
