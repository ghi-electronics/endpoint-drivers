"""Sitronix ST7735 128x160 (or 160x128 rotated) SPI TFT driver for GHI
Endpoint. Subclass of GHIElectronics.Endpoint.Devices.Display's
DisplayController, so applications use the same Enable / Flush pattern as
the built-in parallel panel. The same API as .NET's
GHIElectronics.Endpoint.Drivers.Sitronix.ST7735. The caller passes in an
already-opened SpiDevice plus a GpioController.

    from GHIElectronics.Endpoint.Core import SpiController
    from GHIElectronics.Endpoint.Pins import EPM815
    from GHIElectronics.Endpoint.Devices.Gpio import GpioController
    from GHIElectronics.Endpoint.Devices.Spi import SpiDevice
    from GHIElectronics.Endpoint.Drivers.Sitronix.ST7735 import ST7735Controller

    SpiController.Initialize(EPM815.Spi.Spi1)
    gpio = GpioController()
    spi = SpiDevice.Create(ST7735Controller.GetConnectionSettings(EPM815.Spi.Spi1))
    tft = ST7735Controller(spi, cs=EPM815.Gpio.Pin.PA14, dc=EPM815.Gpio.Pin.PA10,
                           reset=EPM815.Gpio.Pin.PF4, gpio=gpio)
    tft.Enable()
    tft.Flush(rgb565Bytes)
"""

import time
from enum import IntEnum

from GHIElectronics.Endpoint.Core import ArgumentException, NotSupportedException
from GHIElectronics.Endpoint.Devices.Display import DisplayController, PixelFormat
from GHIElectronics.Endpoint.Devices.Gpio import PinMode, PinValue
from GHIElectronics.Endpoint.Devices.Spi import SpiConnectionSettings, SpiMode

__all__ = ["ST7735CommandId", "DataFormat", "ST7735Controller"]


class ST7735CommandId(IntEnum):
    # System
    NOP = 0x00; SWRESET = 0x01; RDDID = 0x04; RDDST = 0x09
    RDDPM = 0x0A; RDDMADCTL = 0x0B; RDDCOLMOD = 0x0C; RDDIM = 0x0D; RDDSM = 0x0E
    SLPIN = 0x10; SLPOUT = 0x11; PTLON = 0x12; NORON = 0x13
    INVOFF = 0x20; INVON = 0x21; GAMSET = 0x26; DISPOFF = 0x28; DISPON = 0x29
    CASET = 0x2A; RASET = 0x2B; RAMWR = 0x2C; RAMRD = 0x2E
    PTLAR = 0x30; TEOFF = 0x34; TEON = 0x35; MADCTL = 0x36
    IDMOFF = 0x38; IDMON = 0x39; COLMOD = 0x3A
    RDID1 = 0xDA; RDID2 = 0xDB; RDID3 = 0xDC
    # Panel
    FRMCTR1 = 0xB1; FRMCTR2 = 0xB2; FRMCTR3 = 0xB3
    INVCTR = 0xB4; DISSET5 = 0xB6
    PWCTR1 = 0xC0; PWCTR2 = 0xC1; PWCTR3 = 0xC2; PWCTR4 = 0xC3; PWCTR5 = 0xC4
    VMCTR1 = 0xC5; VMOFCTR = 0xC7
    WRID2 = 0xD1; WRID3 = 0xD2
    NVCTR1 = 0xD9; NVCTR2 = 0xDE; NVCTR3 = 0xDF
    GAMCTRP1 = 0xE0; GAMCTRN1 = 0xE1


class DataFormat(IntEnum):
    Rgb565 = 0
    Rgb444 = 1


class ST7735Controller(DisplayController):
    """Sitronix ST7735 SPI TFT. Call Enable after construction, then Flush to push RGB565 pixels."""

    _SPI_CHUNK = 4096

    @staticmethod
    def GetConnectionSettings(busId):
        """Default SPI settings for the ST7735: Mode 3, 8 MHz, CS line 0."""
        settings = SpiConnectionSettings(busId, 0)
        settings.Mode = SpiMode.Mode3
        settings.ClockFrequency = 8_000_000
        return settings

    def __init__(self, spi, cs, dc, reset=-1, gpio=None):
        """spi and gpio are owned by the caller; this driver opens the CS / DC /
        reset pins and releases them on Dispose. Pass -1 for reset if the
        panel has no reset pin wired. As .NET's 4-argument constructor,
        ST7735Controller(spi, cs, dc, gpio) means no reset pin."""
        if gpio is None and not isinstance(reset, int):
            reset, gpio = -1, reset
        if spi is None:
            raise ArgumentException("spi is None")
        if gpio is None:
            raise ArgumentException("gpio is None")
        self._spi, self._gpio = spi, gpio
        self._cs, self._dc, self._reset = cs, dc, reset
        self._rowColumnSwapped = False
        self._enabled = False
        self.DataFormat = DataFormat.Rgb565

        gpio.OpenPin(cs, PinMode.Output)
        gpio.OpenPin(dc, PinMode.Output)
        if reset >= 0:
            gpio.OpenPin(reset, PinMode.Output)
        gpio.Write(cs, PinValue.High)

    @property
    def Width(self):
        return 160 if self._rowColumnSwapped else 128

    @property
    def Height(self):
        return 128 if self._rowColumnSwapped else 160

    @property
    def IsEnabled(self):
        return self._enabled

    def Enable(self):
        self._hard_reset()
        self._initialize()
        self.SetDataFormat(DataFormat.Rgb565)
        self.SetDataAccessControl(swapRowColumn=True, invertRow=False, invertColumn=False, useBgrPanel=False)
        self._set_draw_window(0, 0, self.Width - 1, self.Height - 1)
        self._send_command(ST7735CommandId.DISPON)
        self._enabled = True

    def Disable(self):
        if not self._enabled:
            return
        self._send_command(ST7735CommandId.DISPOFF)
        self._enabled = False

    def _Flush(self, pixels, format_, x, y, width, height):
        if format_ != PixelFormat.Format16bppRgb565:
            raise NotSupportedException("ST7735Controller only supports Format16bppRgb565 today.")
        self._set_draw_window(x, y, x + width - 1, y + height - 1)
        self._send_command(ST7735CommandId.RAMWR)
        self._gpio.Write(self._dc, PinValue.High)
        self._spi_write(pixels)

    def Dispose(self):
        for action in (self.Disable,
                       lambda: self._gpio.ClosePin(self._cs),
                       lambda: self._gpio.ClosePin(self._dc),
                       lambda: self._gpio.ClosePin(self._reset) if self._reset >= 0 else None,
                       self._spi.Dispose):
            try:
                action()
            except Exception:
                pass

    def SetDataAccessControl(self, swapRowColumn, invertRow, invertColumn, useBgrPanel):
        value = 0
        if useBgrPanel:
            value |= 0b0000_1000
        if swapRowColumn:
            value |= 0b0010_0000
        if invertColumn:
            value |= 0b0100_0000
        if invertRow:
            value |= 0b1000_0000
        self._send_command(ST7735CommandId.MADCTL)
        self._send_data(bytes([value]))
        self._rowColumnSwapped = swapRowColumn

    def SetDataFormat(self, dataFormat):
        codes = {DataFormat.Rgb444: 0x03, DataFormat.Rgb565: 0x05}
        if dataFormat not in codes:
            raise NotSupportedException(f"Unsupported data format: {dataFormat}")
        self._send_command(ST7735CommandId.COLMOD)
        self._send_data(bytes([codes[dataFormat]]))
        self.DataFormat = dataFormat

    def _hard_reset(self):
        if self._reset < 0:
            return
        self._gpio.Write(self._reset, PinValue.Low)
        time.sleep(0.05)
        self._gpio.Write(self._reset, PinValue.High)
        time.sleep(0.2)

    def _initialize(self):
        c = ST7735CommandId
        for _ in range(2):
            self._send_command(c.SWRESET)
            time.sleep(0.12)
            self._send_command(c.SLPOUT)
            time.sleep(0.12)
            for command, data in ((c.FRMCTR1, (0x01, 0x2C, 0x2D)),
                                  (c.FRMCTR2, (0x01, 0x2C, 0x2D)),
                                  (c.FRMCTR3, (0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D)),
                                  (c.INVCTR, (0x07,)),
                                  (c.PWCTR1, (0xA2, 0x02, 0x84)),
                                  (c.PWCTR2, (0xC5,)),
                                  (c.PWCTR3, (0x0A, 0x00)),
                                  (c.PWCTR4, (0x8A, 0x2A)),
                                  (c.PWCTR5, (0x8A, 0xEE)),
                                  (c.VMCTR1, (0x0E,)),
                                  (c.GAMCTRP1, (0x0F, 0x1A, 0x0F, 0x18, 0x2F, 0x28, 0x20, 0x22,
                                                0x1F, 0x1B, 0x23, 0x37, 0x00, 0x07, 0x02, 0x10)),
                                  (c.GAMCTRN1, (0x0F, 0x1B, 0x0F, 0x17, 0x33, 0x2C, 0x29, 0x2E,
                                                0x30, 0x30, 0x39, 0x3F, 0x00, 0x07, 0x03, 0x10))):
                self._send_command(command)
                for value in data:
                    self._send_data(bytes([value]))
            time.sleep(0.01)

    def _set_draw_window(self, x, y, xEnd, yEnd):
        self._send_command(ST7735CommandId.CASET)
        self._send_data(bytes([0, x & 0xFF, 0, xEnd & 0xFF]))
        self._send_command(ST7735CommandId.RASET)
        self._send_data(bytes([0, y & 0xFF, 0, yEnd & 0xFF]))

    def _send_command(self, command):
        self._gpio.Write(self._dc, PinValue.Low)
        self._spi_write(bytes([int(command)]))

    def _send_data(self, data):
        self._gpio.Write(self._dc, PinValue.High)
        self._spi_write(data)

    def _spi_write(self, buffer):
        self._gpio.Write(self._cs, PinValue.Low)
        try:
            view = memoryview(buffer)
            for offset in range(0, len(view), self._SPI_CHUNK):
                self._spi.Write(view[offset:offset + self._SPI_CHUNK])
        finally:
            self._gpio.Write(self._cs, PinValue.High)