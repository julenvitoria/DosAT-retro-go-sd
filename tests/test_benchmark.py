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
        
        print("Starting C-side benchmark (1,000,000 instructions)...")
        backend.write_uint32(run_benchmark_flag_addr, 1)
        
        # Wait for completion
        while backend.read_uint32(run_benchmark_flag_addr) != 0:
            time.sleep(0.01)
            
        print("Benchmark complete! Reading results...")
        
        ebx = backend.read_uint32(dtcm_addr + 0 + 3*4)
        cycles = backend.read_uint32(benchmark_cycles_addr)
        insns = backend.read_uint32(syms["benchmark_insns"])
        eip = backend.read_uint32(dtcm_addr + 32)
        eax = backend.read_uint32(dtcm_addr + 0)
        if check_fault(backend, syms):
            return False

        # MIPS from what the core REPORTS it executed, not an assumed count.
        # Under gwemu this number means nothing (it does not model timing,
        # CLAUDE.md: a number without a tier is not a measurement); it is
        # printed, never graded. What IS graded holds on every tier.
        duration = cycles / 280000000.0 if cycles else 0.0
        mips = (insns / duration) / 1000000 if duration else 0.0

        print("-" * 40)
        print("BENCHMARK RESULTS")
        print("-" * 40)
        print(f"Target:       {'Hardware' if args.target == 'hardware' else 'gwemu (speed not meaningful)'}")
        print(f"ARM Cycles:   {cycles}")
        print(f"Instructions: {insns}")
        print(f"End EIP:      {eip}")
        print(f"End EAX:      {eax}")
        print(f"Speed:        {mips:.2f} MIPS")
        print("-" * 40)

        # The guest: EAX = 500,000; 0: DEC EAX, 1: JNZ 0, 3: HLT. So the loop
        # must end with EAX 0, EIP just past the HLT (4), 1,000,001
        # instructions retired and a non-zero cycle count. Until now this test
        # asserted nothing and exited 0 whatever happened.
        ok = True
        for what, got, want in (("EAX", eax, 0), ("EIP", eip, 4),
                                ("instructions", insns, 1000001)):
            if got != want:
                print(f"FAIL: {what} {got}, expected {want}")
                ok = False
        if not cycles:
            print("FAIL: no cycles counted (DWT not running?)")
            ok = False
        print("PASS" if ok else "FAILED")
        return ok

    except KeyboardInterrupt:
        print("Benchmark aborted.")
    finally:
        runner.stop()

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Run CPU Benchmark")
    add_runner_args(parser)
    args = parser.parse_args()
    sys.exit(0 if run_benchmark(args) else 1)
