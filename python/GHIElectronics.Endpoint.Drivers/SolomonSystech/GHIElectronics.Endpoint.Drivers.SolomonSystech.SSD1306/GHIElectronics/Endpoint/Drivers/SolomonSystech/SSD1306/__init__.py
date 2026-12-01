"""Solomon Systech SSD1306 I2C 128x64 OLED driver for GHI Endpoint. Subclass
of GHIElectronics.Endpoint.Devices.Display's DisplayController, so
applications use the same Enable / Flush pattern as the built-in parallel
panel. The OLED is monochrome: Flush takes RGB565 and lights any non-black
pixel. The same API as .NET's GHIElectronics.Endpoint.Drivers.SolomonSystech.SSD1306.

    from GHIElectronics.Endpoint.Core import I2cController
    from GHIElectronics.Endpoint.Pins import EPDomino24
    from GHIElectronics.Endpoint.Devices.I2c import I2cDevice
    from GHIElectronics.Endpoint.Drivers.SolomonSystech.SSD1306 import SSD1306Controller

    I2cController.Initialize(EPDomino24.I2c.I2c1)
    i2c = I2cDevice.Create(SSD1306Controller.GetConnectionSettings(EPDomino24.I2c.I2c1))
    oled = SSD1306Controller(i2c)
    oled.Enable()
    oled.Flush(rgb565Bytes)   # 128 * 64 * 2 bytes
"""

from GHIElectronics.Endpoint.Core import ArgumentException, NotSupportedException
from GHIElectronics.Endpoint.Devices.Display import DisplayController, PixelFormat
from GHIElectronics.Endpoint.Devices.I2c import I2cConnectionSettings

__all__ = ["SSD1306Controller"]

_PANEL_WIDTH = 128
_PANEL_HEIGHT = 64
_PAGES = _PANEL_HEIGHT // 8
_VRAM_BYTES = _PANEL_WIDTH * _PAGES  # 1024


class SSD1306Controller(DisplayController):
    """Solomon Systech SSD1306 128x64 monochrome I2C OLED. Call Enable after
    construction, then Flush to push pixels (non-black = lit)."""

    @staticmethod
    def GetConnectionSettings(busId):
        """Default I2C settings for the SSD1306: 7-bit address 0x3C."""
        return I2cConnectionSettings(busId, 0x3C)

    def __init__(self, i2c):
        """i2c is owned by the caller and released on Dispose."""
        if i2c is None:
            raise ArgumentException("i2c is None")
        self._i2c = i2c
        self._enabled = False
        # The I2C control byte (0x40: data) prefixes the pixels, so the whole
        # frame goes in one Write
        self._vram = bytearray(_VRAM_BYTES + 1)
        self._vram[0] = 0x40

    @property
    def Width(self):
        return _PANEL_WIDTH

    @property
    def Height(self):
        return _PANEL_HEIGHT

    @property
    def IsEnabled(self):
        return self._enabled

    def Enable(self):
        self._initialize()
        self._enabled = True

    def Disable(self):
        if not self._enabled:
            return
        self._send_command(0xAE)  # display off
        self._enabled = False

    def _Flush(self, pixels, format_, x, y, width, height):
        """Source must be Format16bppRgb565; any non-zero pixel lights the
        cell. The whole VRAM is sent on every call, even for a partial region."""
        if format_ != PixelFormat.Format16bppRgb565:
            raise NotSupportedException("SSD1306Controller only supports Format16bppRgb565 today.")
        if x < 0 or y < 0 or width <= 0 or height <= 0 or x + width > _PANEL_WIDTH or y + height > _PANEL_HEIGHT:
            raise ArgumentException("Flush region outside the panel")
        if len(pixels) < width * height * 2:
            raise ArgumentException("Pixel buffer is smaller than the region")

        vram = self._vram
        for row in range(height):
            panel_y = y + row
            base = 1 + (panel_y >> 3) * _PANEL_WIDTH + x
            mask = 1 << (panel_y & 7)
            source = row * width * 2
            for col in range(width):
                if pixels[source + col * 2] or pixels[source + col * 2 + 1]:
                    vram[base + col] |= mask
                else:
                    vram[base + col] &= ~mask & 0xFF
        self._i2c.Write(vram)

    def DrawBufferNative(self, buffer, offset=0, count=None):
        """Pushes a pre-packed VRAM blob (SSD1306 native page/column format,
        Width * Height / 8 bytes). Faster than the RGB565 path when the caller
        already has the panel's native layout."""
        if buffer is None:
            raise ArgumentException("buffer is None")
        if count is None:
            count = len(buffer) - offset
        if count > _VRAM_BYTES:
            raise ArgumentException("Buffer exceeds panel VRAM")
        self._vram[1:1 + count] = bytes(buffer[offset:offset + count])
        self._i2c.Write(self._vram)

    def SetColorFormat(self, invert):
        """Inverts the display (hardware-level inversion)."""
        self._send_command(0xA7 if invert else 0xA6)

    def Dispose(self):
        for action in (self.Disable, self._i2c.Dispose):
            try:
                action()
            except Exception:
                pass

    def _initialize(self):
        for command in (0xAE,              # display off
                        0x00,              # low column address
                        0x10,              # high column address
                        0x40,              # start line address
                        0x81, 0xCF,        # contrast
                        0xA1,              # segment re-map 127 -> 0
                        0xA6,              # normal display (not inverted)
                        0xA8, 0x3F,        # multiplex ratio 1/64
                        0xD3, 0x00,        # display offset = 0
                        0xD5, 0x80,        # clock divide / osc freq
                        0xD9, 0xF1,        # pre-charge period
                        0xDA, 0x12,        # com pins hw config
                        0xDB, 0x40,        # vcomh deselect level
                        0x8D, 0x14,        # charge pump enable
                        0xAF,              # display on
                        0xC8,              # COM output scan dir remap
                        0x20, 0x00,        # horizontal addressing
                        0x21, 0, _PANEL_WIDTH - 1,
                        0x22, 0, _PAGES - 1):
            self._send_command(command)

    def _send_command(self, command):
        self._i2c.Write(bytes([0x00, command]))  # Co=0, D/C#=0 (command)