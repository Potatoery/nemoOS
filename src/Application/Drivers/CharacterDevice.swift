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

import Support

public protocol CharacterDevice: ~Copyable {
    init()
    func initialize()
    func writeCharacter(_ char: UInt8)
    func writeString(_ string: StaticString)
    func writeDecimal(_ value: Int)
    func writeHex(_ value: UInt64)
    func readCharacter() -> UInt8?
}

public typealias ConsoleUART = PL011UART
