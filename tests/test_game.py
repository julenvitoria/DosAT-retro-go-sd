#!/usr/bin/env python3
import time
import sys
import subprocess
import os
import argparse

# Add the project root to sys.path to allow importing scripts.common
sys.path.append(os.path.abspath(os.path.join(os.path.dirname(__file__), '..')))
from scripts.common.runner import build_and_create_runner, add_runner_args
from scripts.common.elf import get_symbols
from scripts.common.faults import check_fault

def run_benchmark(args):
    runner = build_and_create_runner(args)
    runner.start()
    try:
    
        syms = get_symbols("test_core.elf")
        dtcm_addr = syms.get("cpu_state_dtcm")
        ram_addr = syms.get("test_ram")
        run_flag_addr = syms.get("run_flag")
    
        backend = runner.backend
    
        # Trigger C-side benchmark
        run_benchmark_flag_addr = syms.get("run_benchmark_flag")
        benchmark_cycles_addr = syms.get("benchmark_cycles")
        
        benchmark_filesize_addr = syms.get("benchmark_filesize")
        
        print("Waiting for boot...")
        time.sleep(1)

        # The guest image lives in memory-mapped external flash, which needs
        # OCTOSPI setup the bare-metal firmware does not do. The load is
        # therefore host-triggered rather than done at reset -- doing it at
        # reset bus-faults on silicon while passing under gwemu, which models
        # extflash as plain RAM. Only ask for it where extflash is known good.
        if args.target != "qemu":
            print("NOTE: the harness only switches OCTOSPI to memory-mapped "
                  "mode the way gwemu needs (one CR store); on hardware the "
                  "guest load still faults. See docs/04.")
        backend.write_uint32(syms["load_guest_flag"], 1)

        deadline = 50
        while deadline > 0 and backend.read_uint32(syms["load_guest_flag"]) != 0:
            time.sleep(0.1)
            deadline -= 1
        if check_fault(backend, syms):
            return False

        load_status = backend.read_uint32(benchmark_filesize_addr)
        if load_status == 0x1337:
            print("MZ Executable loaded successfully!")
        else:
            print(f"FAIL: MZ load. Status: 0x{load_status:08X}")
            return False


        # NOTHING IS RUN HERE ANY MORE. This test used to set the game going
        # with run_benchmark_flag = 2 and print EIP for ten seconds, asserting
        # nothing. That loop (tests/main.c) starts the image bare -- no DOS, no
        # HLE stubs, IVT all zero -- so the first INT the program makes jumps
        # to 0000:0000 and the CPU runs zeros: the 'bytes at EIP 00 00 ...'
        # it printed for months. Playing a title is tier 2/3's job
        # (test_core_retrogo, scripts/console_play.py); the MZ image itself is
        # checked byte for byte by test_dos's x86_dos_exec() arm. What only
        # this test covers is the path above: FatFs on the extflash vdisk,
        # through OCTOSPI memory-mapped mode, to a loaded .EXE.
        print("PASS: CAT.EXE read from the extflash disk and loaded")
        return True
    except KeyboardInterrupt:
        print("Benchmark aborted.")
    finally:
        runner.stop()

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Run CPU Benchmark")
    add_runner_args(parser)
    args = parser.parse_args()
    sys.exit(0 if run_benchmark(args) else 1)
