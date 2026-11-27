"""
2-core cached config (private L1I/L1D per core, shared L2) for testing
multi-thread CIM RowOp consistency / TSO litmus tests.
Based on configs/cim/cim_cpu.py.
"""

import optparse
import os
import shlex

import m5
from m5.objects import *


def addOptions(parser):
    parser.add_option(
        "--cmd",
        type="string",
        default="",
        help="Command to execute (use quotes for args)",
    )
    parser.add_option(
        "--cpu",
        type="choice",
        choices=["timing", "o3"],
        default="o3",
        help="CPU model: 'timing' or 'o3'",
    )


class L1ICache(Cache):
    size = "32KiB"
    assoc = 8
    tag_latency = 2
    data_latency = 2
    response_latency = 2
    mshrs = 16
    tgts_per_mshr = 32
    write_buffers = 400


class L1DCache(Cache):
    size = "32KiB"
    assoc = 8
    tag_latency = 2
    data_latency = 2
    response_latency = 2
    mshrs = 16
    tgts_per_mshr = 32
    write_buffers = 400


class L2Cache(Cache):
    size = "256KiB"
    assoc = 4
    tag_latency = 20
    data_latency = 20
    response_latency = 20
    mshrs = 32
    tgts_per_mshr = 24
    write_buffers = 400


parser = optparse.OptionParser()
addOptions(parser)
(options, args) = parser.parse_args()

system = System()
system.clk_domain = SrcClockDomain()
system.clk_domain.clock = "4GHz"
system.clk_domain.voltage_domain = VoltageDomain()

system.mem_mode = "timing"
system.mem_ranges = [AddrRange("512MiB")]

num_cpus = 2
if options.cpu == "o3":
    system.cpu = [X86O3CPU(cpu_id=i) for i in range(num_cpus)]
else:
    system.cpu = [X86TimingSimpleCPU(cpu_id=i) for i in range(num_cpus)]

system.l2bus = SystemXBar()
system.l2cache = L2Cache()
system.l2cache.cpu_side = system.l2bus.mem_side_ports

system.membus = SystemXBar()
system.l2cache.mem_side = system.membus.cpu_side_ports

for i in range(num_cpus):
    cpu = system.cpu[i]
    cpu.icache = L1ICache()
    cpu.dcache = L1DCache()
    cpu.icache.cpu_side = cpu.icache_port
    cpu.dcache.cpu_side = cpu.dcache_port
    cpu.icache.mem_side = system.l2bus.cpu_side_ports
    cpu.dcache.mem_side = system.l2bus.cpu_side_ports

    cpu.createInterruptController()
    cpu.interrupts[0].pio = system.membus.mem_side_ports
    cpu.interrupts[0].int_requestor = system.membus.cpu_side_ports
    cpu.interrupts[0].int_responder = system.membus.mem_side_ports

system.mem_ctrl = MemCtrl()
system.mem_ctrl.dram = DDR4_2400_8x8()
system.mem_ctrl.dram.range = system.mem_ranges[0]
system.mem_ctrl.dram.addr_mapping = "RaBaSuRoCh"
system.mem_ctrl.port = system.membus.mem_side_ports

system.system_port = system.membus.cpu_side_ports

system.huge_page_pool_base = 0x10000000
system.huge_pages_nr = 20
system.huge_page_size = "2MiB"

thispath = os.path.dirname(os.path.realpath(__file__))
if options.cmd:
    cmd_parts = shlex.split(options.cmd)
    binary = cmd_parts[0]
else:
    binary = os.path.join(
        thispath, "../../tests/test-progs/cim/bin/cim_test_litmus"
    )
    cmd_parts = [binary, "mp", "0", "5"]

system.workload = SEWorkload.init_compatible(binary)

process = Process()
process.cmd = cmd_parts

for cpu in system.cpu:
    cpu.workload = process
    cpu.createThreads()

root = Root(full_system=False, system=system)
m5.instantiate()

print("Beginning 2-core simulation!")
exit_event = m5.simulate()
print(f"Exiting @ tick {m5.curTick()} because {exit_event.getCause()}")
