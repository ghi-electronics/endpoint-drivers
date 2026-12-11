"""OmniVision OV9655 camera (1.3 MP, parallel output) for GHI Endpoint's DCMI.

The board takes the pictures with DcmiController; this driver sets the camera up
over I2C (SCCB), as TinyCLR OS's Ov9655 driver, and tells the DCMI how the
camera's wires behave and what it sends:

    from GHIElectronics.Endpoint.Core import I2cController
    from GHIElectronics.Endpoint.Pins import EPM815
    from GHIElectronics.Endpoint.Devices.Gpio import GpioController
    from GHIElectronics.Endpoint.Devices.Camera import DcmiController
    from GHIElectronics.Endpoint.Drivers.Omnivision.OV9655 import OV9655Controller

    I2cController.Initialize(EPM815.I2c.I2c6)
    gpio = GpioController()
    dcmi = DcmiController(EPM815.Dcmi.Dcmi1)
    camera = OV9655Controller(dcmi, EPM815.I2c.I2c6, gpio,
                              resetPin=EPM815.Gpio.Pin.PA5, powerDownPin=EPM815.Gpio.Pin.PC13)
    camera.SetResolution(OV9655Controller.Resolution.Vga)   # RGB565, 640 x 480
    picture = bytearray(dcmi.FrameSize)
    dcmi.Capture(picture, 1000)
"""

import math
import time
from enum import IntEnum

from GHIElectronics.Endpoint.Core import ArgumentException, ArgumentOutOfRangeException, InvalidOperationException
from GHIElectronics.Endpoint.Devices.Camera import (DcmiPixelFormat, DcmiSettings, ExtendedDataMode,
                                                    SynchronizationMode)
from GHIElectronics.Endpoint.Devices.Gpio import PinMode, PinValue
from GHIElectronics.Endpoint.Devices.I2c import I2cConnectionSettings, I2cDevice

__all__ = ["OV9655Controller"]

# Registers
_PID, _VER, _COM7, _CLKRC = 0x0A, 0x0B, 0x12, 0x11

# The frame rate at the table's clock divider (CLKRC 1) per Hz of the camera clock:
# 20 frames per second at 16 MHz, measured on EPM815 Dev
_FRAMES_PER_SECOND_PER_HZ = 20.0 / 16_000_000
_TABLE_CLOCK_DIVIDER = 1

# VGA RGB565, from TinyCLR OS's Ov9655 driver (register, value). One change:
# DBLV (0x6B) is 0x4A, not 0x5A: 0x5A bypasses the camera's internal 1.8 V
# regulator, which turns the camera off on modules that do not feed 1.8 V (it
# answers again only after a power cycle).
_VGA = bytes([
    0x00, 0x00, 0x01, 0x80, 0x02, 0x80, 0xB5, 0x00, 0x35, 0x00, 0xA8, 0xC1,
    0x3A, 0xCC, 0x3D, 0x99, 0x77, 0x02, 0x13, 0xE7, 0x26, 0x72, 0x27, 0x08,
    0x28, 0x08, 0x2C, 0x08, 0xAB, 0x04, 0x6E, 0x00, 0x6D, 0x55, 0x00, 0x11,
    0x10, 0x7B, 0xBB, 0xAE, 0x11, 0x01, 0x72, 0x00, 0x3E, 0x0C, 0x74, 0x3A,
    0x76, 0x01, 0x75, 0x35, 0x73, 0x00, 0xC7, 0x80, 0x62, 0x00, 0x63, 0x00,
    0x64, 0x02, 0x65, 0x20, 0x66, 0x01, 0xC3, 0x4E, 0x33, 0x00, 0xA4, 0x50,
    0xAA, 0x92, 0xC2, 0x01, 0xC1, 0xC8, 0x1E, 0x14, 0xA9, 0xEF, 0x0E, 0x61,
    0x39, 0x57, 0x0F, 0x48, 0x24, 0x3C, 0x25, 0x36, 0x12, 0x63, 0x03, 0x12,
    0x32, 0xFF, 0x17, 0x16, 0x18, 0x02, 0x19, 0x01, 0x1A, 0x3D, 0x36, 0xFA,
    0x69, 0x0A, 0x8C, 0x8D, 0xC0, 0xAA, 0x40, 0xD0, 0x43, 0x14, 0x44, 0xF0,
    0x45, 0x46, 0x46, 0x62, 0x47, 0x2A, 0x48, 0x3C, 0x59, 0x85, 0x5A, 0xA9,
    0x5B, 0x64, 0x5C, 0x84, 0x5D, 0x53, 0x5E, 0x0E, 0x6C, 0x0C, 0xC6, 0x85,
    0xCB, 0xF0, 0xCC, 0xD8, 0x71, 0x78, 0xA5, 0x68, 0x6F, 0x9E, 0x42, 0xC0,
    0x3F, 0x82, 0x8A, 0x23, 0x14, 0x3A, 0x3B, 0xCC, 0x34, 0x3D, 0x41, 0x40,
    0xC9, 0xE0, 0xCA, 0xE8, 0xCD, 0x93, 0x7A, 0x20, 0x7B, 0x1C, 0x7C, 0x28,
    0x7D, 0x3C, 0x7E, 0x5A, 0x7F, 0x68, 0x80, 0x76, 0x81, 0x80, 0x82, 0x88,
    0x83, 0x8F, 0x84, 0x96, 0x85, 0xA3, 0x86, 0xAF, 0x87, 0xC4, 0x88, 0xD7,
    0x89, 0xE8, 0x4F, 0x98, 0x50, 0x98, 0x51, 0x00, 0x52, 0x28, 0x53, 0x70,
    0x54, 0x98, 0x58, 0x1A, 0x6B, 0x4A, 0x90, 0x92, 0x91, 0x92, 0x9F, 0x90,
    0xA0, 0x90, 0x16, 0x24, 0x2A, 0x00, 0x2B, 0x00, 0xAC, 0x80, 0xAD, 0x80,
    0xAE, 0x80, 0xAF, 0x80, 0xB2, 0xF2, 0xB3, 0x20, 0xB4, 0x20, 0xB6, 0xAF,
    0x29, 0x15, 0x9D, 0x02, 0x9E, 0x02, 0x9E, 0x02, 0x04, 0x03, 0x05, 0x2E,
    0x06, 0x2E, 0x07, 0x2E, 0x08, 0x2E, 0x2F, 0x2E, 0x4A, 0xE9, 0x4B, 0xDD,
    0x4C, 0xDD, 0x4D, 0xDD, 0x4E, 0xDD, 0x70, 0x06, 0xA6, 0x40, 0xBC, 0x02,
    0xBD, 0x01, 0xBE, 0x02, 0xBF, 0x01, 0x09, 0x11, 0x09, 0x01,
])


class OV9655Controller:
    """The OmniVision OV9655 camera on the DCMI"""

    DefaultAddress = 0x30
    """7-bit I2C address of the OV9655 (0x60 in 8-bit form)"""

    class Resolution(IntEnum):
        """The picture sizes"""

        Vga = 0
        """640 x 480, RGB565"""

    def __init__(self, dcmi, i2cBus, gpio=None, resetPin=-1, powerDownPin=-1, clock=16_000_000,
                 clockFromBoard=True, address=DefaultAddress):
        """Powers the camera up and checks that it answers. The I2C bus must be initialized
        (I2cController.Initialize).

        dcmi: the DcmiController the camera is connected to. i2cBus: its I2C bus (for example
        EPM815.I2c.I2c6). gpio: for the reset and power-down pins, if the camera has them.
        resetPin: low = reset, or -1. powerDownPin: high = off, or -1. clock: the camera's clock
        in Hz, 10 to 48 MHz (16 MHz as TinyCLR). clockFromBoard: True, the board gives the
        camera its clock; False, the camera has its own oscillator of clock Hz, and the board's
        clock pin stays free."""
        if clock < 10_000_000 or clock > 48_000_000:
            raise ArgumentOutOfRangeException("The OV9655 takes a 10 to 48 MHz clock")
        if (resetPin >= 0 or powerDownPin >= 0) and gpio is None:
            raise ArgumentException("A GpioController is needed for the reset and power-down pins")
        self._dcmi = dcmi
        self._gpio = gpio
        self._reset_pin = resetPin
        self._power_down_pin = powerDownPin
        self._clock = clock
        self._i2c = None
        self._disposed = False
        self.CurrentResolution = OV9655Controller.Resolution.Vga
        """The picture size in use"""

        # How the OV9655's wires behave: HSYNC low between lines, VSYNC high
        # between frames, data on the rising edge of PIXCLK, 8 bits
        dcmi.SetActiveSettings(DcmiSettings(HorizontalSyncPolarity=False, VerticalSyncPolarity=True,
                                            PixelClockPolarity=True,
                                            SynchronizationMode=SynchronizationMode.Hardware,
                                            ExtendedDataMode=ExtendedDataMode.Extended8bit,
                                            SourceClock=clock if clockFromBoard else 0))

        # The clock first: the camera does not answer without it
        dcmi.Enable()
        if powerDownPin >= 0:
            gpio.OpenPin(powerDownPin, PinMode.Output, PinValue.Low)
        if resetPin >= 0:
            gpio.OpenPin(resetPin, PinMode.Output, PinValue.Low)
            time.sleep(0.02)
            gpio.Write(resetPin, PinValue.High)
        time.sleep(0.02)

        try:
            self._i2c = I2cDevice.Create(I2cConnectionSettings(i2cBus, address))
            try:
                chip = self.ChipId
            except OSError:
                chip = 0
            if chip >> 8 != 0x96:
                raise InvalidOperationException(
                    f"No OV9655 answers at address 0x{address:02X} on this I2C bus: "
                    "check the wiring, the clock and the pins")
            self._write(_COM7, 0x80)  # reset all registers
            time.sleep(0.1)
            self.SetResolution(OV9655Controller.Resolution.Vga)
        except BaseException:
            self.Dispose()
            raise

    @property
    def ChipId(self):
        """Product and version (registers 0x0A and 0x0B): 0x9656 or 0x9657 for an OV9655"""
        return (self._read(_PID) << 8) | self._read(_VER)

    def SetResolution(self, resolution):
        """Sets the camera's picture size, and the DCMI to the same. Not while the DCMI streams."""
        resolution = OV9655Controller.Resolution(resolution)
        if resolution == OV9655Controller.Resolution.Vga:
            for i in range(0, len(_VGA), 2):
                self._write(_VGA[i], _VGA[i + 1])
                time.sleep(0.002)
            self._dcmi.SetFormat(640, 480, DcmiPixelFormat.Rgb565)
        self.CurrentResolution = resolution

    @property
    def _max_frame_rate(self):
        return self._clock * _FRAMES_PER_SECOND_PER_HZ

    @property
    def FrameRate(self):
        """Pictures per second. The camera divides its clock in whole steps, so it takes the
        nearest rate at or below the one asked for, and reading it back gives that rate: at a
        16 MHz clock 20, 10, 6.7, 5 and so on."""
        return self._max_frame_rate * (_TABLE_CLOCK_DIVIDER + 1) / ((self._read(_CLKRC) & 0x3F) + 1)

    @FrameRate.setter
    def FrameRate(self, value):
        if not value > 0:
            raise ArgumentOutOfRangeException("The frame rate must be more than 0")
        # rate = top / (divider + 1); the smallest divider that does not go over value
        top = self._max_frame_rate * (_TABLE_CLOCK_DIVIDER + 1)
        divider = math.ceil(top / value - 1e-9) - 1
        divider = min(max(divider, _TABLE_CLOCK_DIVIDER), 0x3F)
        self._write(_CLKRC, (self._read(_CLKRC) & 0xC0) | divider)

    def Dispose(self):
        """Puts the camera in power-down, stops the board's camera clock, and frees the pins"""
        if self._disposed:
            return
        self._disposed = True
        if self._power_down_pin >= 0 and self._gpio.IsPinOpen(self._power_down_pin):
            self._gpio.Write(self._power_down_pin, PinValue.High)
            self._gpio.ClosePin(self._power_down_pin)
        if self._reset_pin >= 0 and self._gpio.IsPinOpen(self._reset_pin):
            self._gpio.ClosePin(self._reset_pin)
        if self._i2c is not None:
            self._i2c.Dispose()
        self._dcmi.Disable()

    def __enter__(self):
        return self

    def __exit__(self, *exception):
        self.Dispose()

    # SCCB: a write, then a separate read (no repeated start)
    def _read(self, register):
        self._i2c.WriteByte(register)
        return self._i2c.ReadByte()

    def _write(self, register, value):
        self._i2c.Write(bytes([register, value & 0xFF]))
