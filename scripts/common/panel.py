"""Restart the target with the panel's power cut first.

A reset over the probe leaves the panel powered, and the firmware's lcd_init()
on a panel that never lost power sometimes leaves it WHITE while everything
behind it runs: on 2026-12-16 the owner found the console so, alive in the
launcher, and a framebuffer capture of it looked perfect -- no capture can
show this. The firmware knows: before a hot boot it runs lcd_deinit(), "Full
panel power-down before hot boot" (Core/Src/porting/odroid_system.c). This does
the same from the host. Every script that restarts the console goes through
restart(), never a bare reset_and_halt() + resume().
"""
import time

RCC_AHB4ENR = 0x580244E0
GPIODEN = 1 << 3
GPIOD = 0x58020C00          # MODER at +0, ODR at +0x14, BSRR at +0x18
MODER, ODR, BSRR = GPIOD, GPIOD + 0x14, GPIOD + 0x18
# gw_lcd.c, gw_set_power_1V8() / _3V3(): PD1 HIGH = 1.8 V off, PD4 LOW = 3.3 V off
PIN_1V8, PIN_3V3 = 1, 4
COLLAPSE_S = 0.5            # the firmware waits 20 ms; nobody is in a hurry here


def panel_off(backend, wait=COLLAPSE_S):
    """Cut the panel's two supplies and wait for them to fall. Leaves the CPU
    halted: a running firmware could switch them on again."""
    backend.halt()
    # The GPIO clock: on under the firmware, not promised under anything else.
    backend.write_uint32(RCC_AHB4ENR, backend.read_uint32(RCC_AHB4ENR) | GPIODEN)
    # Levels before directions, so a pin that becomes an output is already right.
    backend.write_uint32(BSRR, (1 << PIN_1V8) | (1 << (PIN_3V3 + 16)))
    mode = backend.read_uint32(MODER)
    for pin in (PIN_1V8, PIN_3V3):
        mode = (mode & ~(3 << (2 * pin))) | (1 << (2 * pin))
    backend.write_uint32(MODER, mode)
    time.sleep(wait)


def reset_and_halt(backend):
    """backend.reset_and_halt() with the panel off first. The reset happens
    even if the cut fails: a probe hiccup must not leave the target halted."""
    try:
        panel_off(backend)
    finally:
        backend.reset_and_halt()


def restart(backend):
    """Reset and run."""
    reset_and_halt(backend)
    backend.resume()
