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

// The console UART on every board nemoOS runs on: a PL011, reached through its
// TTBR1 alias (nemo_platform_memory.h).
public struct PL011UART: CharacterDevice {
    public init() {}

    @inline(__always)
    private var baseAddress: UInt { UInt(nemo_uart_base_address()) }
    
    @inline(__always)
    private var dr: UInt { return baseAddress + 0x00 }
    
    @inline(__always)
    private var fr: UInt { return baseAddress + 0x18 }
    
    private var isTransmitFIFOFull: Bool {
        @inline(__always) get {
            return (mmio_read(fr) & (1 << 5)) != 0
        }
    }
    
    private var isReceiveFIFOEmpty: Bool {
        @inline(__always) get {
            return (mmio_read(fr) & (1 << 4)) != 0
        }
    }
    
    @inline(__always)
    public func initialize() {
        // QEMU Virtual PL011 does not require separate divisor initialization.
    }
    
    @inline(__always)
    public func readCharacter() -> UInt8? {
        if isReceiveFIFOEmpty {
            return nil
        }
        return UInt8(mmio_read(dr) & 0xFF)
    }
    
    @inline(__always)
    public func writeCharacter(_ char: UInt8) {
        while isTransmitFIFOFull {}
        mmio_write(dr, UInt32(char))
    }
    
    @inline(__always)
    public func writeString(_ string: StaticString) {
        let count = string.utf8CodeUnitCount
        if count > 0 {
            let pointer = string.utf8Start
            for i in 0..<count {
                let char = pointer[i]
                if char == UInt8(ascii: "\n") {
                    writeCharacter(UInt8(ascii: "\r"))
                }
                writeCharacter(char)
            }
        }
    }
    
    @inline(__always)
    private func writeDecimalRecursive(_ value: Int) {
        if value >= 10 {
            writeDecimalRecursive(value / 10)
        }
        writeCharacter(UInt8(ascii: "0") + UInt8(value % 10))
    }
    
    @inline(__always)
    public func writeDecimal(_ value: Int) {
        if value < 0 {
            writeCharacter(UInt8(ascii: "-"))
            writeDecimalRecursive(-value)
        } else {
            writeDecimalRecursive(value)
        }
    }
    
    @inline(__always)
    private func writeHexDigit(_ val: UInt8) {
        if val < 10 {
            writeCharacter(UInt8(ascii: "0") + val)
        } else {
            writeCharacter(UInt8(ascii: "A") + (val - 10))
        }
    }
    
    @inline(__always)
    public func writeHex(_ value: UInt64) {
        writeString("0x")
        for i in (0..<16).reversed() {
            let shift = i * 4
            let digit = UInt8((value >> shift) & 0xF)
            writeHexDigit(digit)
        }
    }
}
