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

struct EventQueue: ~Copyable {
    private let buffer: UnsafeMutableBufferPointer<event_t>
    private let capacity: Int
    private let headAddr: UnsafeMutablePointer<Int32>
    private let tailAddr: UnsafeMutablePointer<Int32>
    
    init(buffer: UnsafeMutableBufferPointer<event_t>, headAddr: UnsafeMutablePointer<Int32>, tailAddr: UnsafeMutablePointer<Int32>) {
        self.buffer = buffer
        self.capacity = buffer.count
        self.headAddr = headAddr
        self.tailAddr = tailAddr
    }
    
    // Single-producer publish, made single-producer in fact: dispatch_gic_irq
    // runs on the owning core and its chain enqueues too, so an interrupt
    // between the load of `tail` and its store wrote the same slot and lost the
    // outer event (a continuation vanished this way). Masking IRQ and FIQ across
    // the claim restores the invariant; dequeue and stealing are already a
    // compare-exchange on `head`.
    @inline(__always)
    mutating func enqueue(handler: @escaping @convention(c) (UnsafeMutableRawPointer?) -> Void, context: UnsafeMutableRawPointer? = nil, priority: UInt8 = 0) -> Bool {
        let flags = nemo_irq_save()

        let tail = atomic_load_int32(tailAddr)
        let head = atomic_load_int32(headAddr)
        
        let nextTail = (tail + 1) % Int32(capacity)
        if nextTail == head {
            nemo_irq_restore(flags)
            return false
        }
        
        let event = event_t(handler: handler, context: context, priority: priority)
        buffer[Int(tail)] = event
        
        atomic_store_int32(tailAddr, nextTail)
        nemo_irq_restore(flags)
        return true
    }
    
    // SPMC dequeue and steal (owner and thief cores): a compare-exchange on
    // `head` claims the item, and one that loses the race retries.
    @inline(__always)
    mutating func dequeue() -> event_t? {
        while true {
            var head = atomic_load_int32(headAddr)
            let tail = atomic_load_int32(tailAddr)
            
            if head == tail {
                return nil
            }
            
            let event = buffer[Int(head)]
            let nextHead = (head + 1) % Int32(capacity)
            
            if atomic_compare_and_swap_int32(headAddr, &head, nextHead) {
                return event
            }
        }
    }
}

//===----------------------------------------------------------------------===//
// O(1) Static Memory Direct-Binding Resolver (Guarantees zero-escape register allocation)
//===----------------------------------------------------------------------===//

// nil for a CPU Linux has not brought up: it has no state yet.
@inline(__always)
func getCoreQueue(coreId: Int) -> EventQueue? {
    let ring = get_core_ring(Int32(coreId))
    guard let poolPointer = ring.pool else { return nil }
    let poolSize = Int(get_core_event_pool_size())
    let buffer = UnsafeMutableBufferPointer<event_t>(start: poolPointer, count: poolSize)
    return EventQueue(buffer: buffer, headAddr: ring.head!, tailAddr: ring.tail!)
}

// SEV after every enqueue: a core whose idle path found nothing and is about
// to wfe would otherwise sleep holding work an interrupt queued in between;
// the event register makes an SEV that arrives before the wfe end it. A Linux
// CPU's idle waits in wfi instead and is woken by an IPI.
@_cdecl("enqueue_event_bridge")
public func enqueue_event_bridge(handler: @escaping @convention(c) (UnsafeMutableRawPointer?) -> Void, context: UnsafeMutableRawPointer?) {
    let coreId = Int(get_core_id())
    var queue = getCoreQueue(coreId: coreId)!
    if !queue.enqueue(handler: handler, context: context, priority: 0) {
        ConsoleUART().writeString("[NEMO-FATAL] enqueue_event_bridge: core event queue is full\n")
    }
    send_event_multicore()
}

//===----------------------------------------------------------------------===//
// ARM64 Exception and Interrupt Vector Handlers (Stability & Core Scalability)
//===----------------------------------------------------------------------===//



@_silgen_name("set_core_current_ctx")
func set_core_current_ctx(_ coreId: UInt32, _ ctx: UnsafeMutableRawPointer?)







@_cdecl("handle_sync_exception")
func handle_sync_exception(esr: UInt64, far: UInt64, elr: UInt64, regs: UnsafePointer<UInt64>) {
    let uart = ConsoleUART()
    uart.writeString("\n  [EXCEPTION-GUARD] -----------------------------------------------------\n")
    uart.writeString("  [EXCEPTION-GUARD] >>> CAPTURED: Synchronous Exception Trap!\n")
    uart.writeString("  [EXCEPTION-GUARD]   - Core ID            : ")
    uart.writeDecimal(Int(get_core_id()))
    uart.writeString("\n  [EXCEPTION-GUARD]   - ESR_EL1 (Syndrome) : ")
    uart.writeHex(esr)
    uart.writeString("\n  [EXCEPTION-GUARD]   - FAR_EL1 (Fault VA) : ")
    uart.writeHex(far)
    uart.writeString("\n  [EXCEPTION-GUARD]   - ELR_EL1 (Ret Addr) : ")
    uart.writeHex(elr)
    uart.writeString("\n  [EXCEPTION-GUARD]   - LR/x30 (Caller)    : ")
    uart.writeHex(regs[30])
    uart.writeString("\n  [EXCEPTION-GUARD]   - FP/x29             : ")
    uart.writeHex(regs[29])
    uart.writeString("\n  [EXCEPTION-GUARD]   - Arg0/x0            : ")
    uart.writeHex(regs[0])
    uart.writeString("\n  [EXCEPTION-GUARD]   - Arg1/x1            : ")
    uart.writeHex(regs[1])
    uart.writeString("\n  [EXCEPTION-GUARD] -----------------------------------------------------\n\n")
    nemo_dump_user_translation(UInt(far))
}






@_silgen_name("nemo_start_kernel")
func nemo_start_kernel()


@main
struct Application {
    // Core 0 initializes the UART and queues start_kernel (KUnit then runs at
    // late_initcall); other cores become the CPU Linux brought up (PSCI CPU_ON).
    // Each core's event loop takes, in order: its inbox (frames only it may run),
    // nothing else until Linux has brought it up, its run queue, its event ring,
    // another core's runnable task, another core's events;
    // with nothing anywhere it idles as Linux's idle loop would, RCU told. A CPS
    // event's handler is the dispatcher bridge, never the transformed function.
    static func main() {
        let uart = ConsoleUART()

        let coreId = Int(get_core_id())

        if coreId == 0 {
            uart.initialize()

            uart.writeString("\n\r-----------------------------------------------\n")
            uart.writeString(" Welcome to nemoOS! (Event-Loop Kernel)\n")
            uart.writeString(" Built with Embedded Swift\n")
            uart.writeString("-----------------------------------------------\n\n")

            uart.writeString("[BOOT] Operating CPU Core ID: 0\n")

            uart.writeString("\n[BOOT] ------------------------------------------------------------\n")
            uart.writeString("[BOOT] Injecting CPS-Transformed Linux Normal Entry into EventQueue!\n")
            uart.writeString("[BOOT] ------------------------------------------------------------\n")

            enqueue_event_bridge(handler: { _ in
                nemo_start_kernel()
            }, context: nil)

        } else {
            uart.writeString("[BOOT] CPU Core ")
            uart.writeDecimal(coreId)
            uart.writeString(" woken up and initialized successfully!\n")
            nemo_secondary_linux_start(Int32(coreId))
        }
        
        var eventQueue = getCoreQueue(coreId: coreId)!
        
        if coreId == 0 {
            let poolSize = Int(get_core_event_pool_size())
            uart.writeString("[BOOT] Event Queue initialized (Capacity: ")
            uart.writeDecimal(poolSize)
            uart.writeString(").\n\n")
            
            uart.writeString("[BOOT] Core 0 early boot finished.\n\n")
        }
        
        uart.writeString("[BOOT] Core ")
        uart.writeDecimal(coreId)
        uart.writeString(" entering Event Loop...\n")
        
        if coreId == 0 {
            uart.writeString("=================== [RUNLOOP START] ===================\n")
        }
        
        while true {
            if nemo_inbox_run(Int32(coreId)) != 0 {
                continue
            }
            if nemo_core_is_up(Int32(coreId)) == 0 {
                nemo_core_down_wait(Int32(coreId))
                continue
            }
            if nemo_runq_run(Int32(coreId)) != 0 {
                continue
            }
            if let event = eventQueue.dequeue() {
                if let handler = event.handler {
                    handler(event.context)
                    
                    set_core_current_ctx(UInt32(coreId), nil)
                }
            } else {
                if nemo_runq_steal(Int32(coreId)) != 0 {
                    continue
                }
                var stoleTask = false
                let maxCores = Int(get_max_cores())
                for i in 1..<maxCores {
                    let targetCoreId = (coreId + i) % maxCores
                    guard var targetQueue = getCoreQueue(coreId: targetCoreId) else { continue }
                    if let stolenEvent = targetQueue.dequeue() {
                        stoleTask = true
                        if let handler = stolenEvent.handler {
                            handler(stolenEvent.context)
                            set_core_current_ctx(UInt32(coreId), nil)
                        }
                        break
                    }
                }
                
                if !stoleTask {
                    nemo_cpu_idle(Int32(coreId))
                }
            }
        }
    }
}
