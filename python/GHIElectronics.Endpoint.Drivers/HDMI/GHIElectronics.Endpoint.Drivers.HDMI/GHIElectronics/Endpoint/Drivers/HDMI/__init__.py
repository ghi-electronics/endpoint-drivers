"""HDMI display: draws on the monitor attached to the board's HDMI port, at
the monitor's own resolution. Works on any board with HDMI, such as the
Raspberry Pi Zero 2 W. No pins, no bus, no board-specific knowledge. The same API as .NET's
GHIElectronics.Endpoint.Drivers.HDMI.

Subclass of GHIElectronics.Endpoint.Devices.Display's DisplayController, so
user code treats HDMI exactly like the parallel LCD on Endpoint boards or the
ST7735 / SSD1306 panels:

    from GHIElectronics.Endpoint.Devices.Display import PixelFormat
    from GHIElectronics.Endpoint.Drivers.HDMI import HdmiController

    display = HdmiController()
    display.Enable()
    display.Flush(pixels, PixelFormat.Format16bppRgb565)

Width and Height are the monitor's, read at Enable.
"""

import os

from GHIElectronics.Endpoint.Core import ArgumentException, InvalidOperationException, NotSupportedException
from GHIElectronics.Endpoint.Devices.Display import DisplayController, PixelFormat
# The same row conversion as the built-in parallel display, so HDMI behaves
# identically for the same source formats
from GHIElectronics.Endpoint.Devices.Display import _convert_row

__all__ = ["HdmiController"]

_SOURCE_BYTES = {
    PixelFormat.Format16bppRgb565: 2,
    PixelFormat.Format24bppRgb: 3,
    PixelFormat.Format32bppRgb: 4,
    PixelFormat.Format32bppArgb: 4,
}


def _read_int(name, fallback):
    try:
        with open(f"/sys/class/graphics/fb0/{name}") as f:
            return int(f.read().strip())
    except (OSError, ValueError):
        return fallback


def _read_size(name):
    try:
        with open(f"/sys/class/graphics/fb0/{name}") as f:
            parts = f.read().strip().split(",")
        return int(parts[0]), int(parts[1])
    except (OSError, ValueError, IndexError):
        return 0, 0  # Enable still opens fb0; the program can check Width / Height


class HdmiController(DisplayController):
    """The HDMI display: draws on the monitor attached to the board's HDMI port."""

    def __init__(self):
        self._fb = None
        self._width = self._height = self._bpp = self._stride = 0

    @property
    def Width(self):
        return self._width

    @property
    def Height(self):
        return self._height

    @property
    def IsEnabled(self):
        return self._fb is not None

    def Enable(self):
        """Turns the display on, with the monitor's resolution and pixel format."""
        if self._fb is not None:
            return
        self._width, self._height = _read_size("virtual_size")
        self._bpp = _read_int("bits_per_pixel", 32)
        self._stride = _read_int("stride", self._width * (self._bpp // 8))
        self._fb = os.open("/dev/fb0", os.O_WRONLY)

    def Disable(self):
        """Turns the display off. The monitor keeps showing what was last drawn."""
        if self._fb is not None:
            os.close(self._fb)
            self._fb = None

    def Dispose(self):
        try:
            self.Disable()
        except Exception:
            pass

    def _Flush(self, pixels, format_, x, y, width, height):
        """Blits a rectangle, converting the source pixels to the framebuffer's bpp (16, 24 or 32)."""
        if self._fb is None:
            raise InvalidOperationException("Flush called before Enable")
        if x < 0 or y < 0 or width <= 0 or height <= 0 or x + width > self._width or y + height > self._height:
            raise ArgumentException("Flush rectangle is outside the panel")
        source_bytes = _SOURCE_BYTES.get(format_)
        if source_bytes is None:
            raise NotSupportedException(f"Unsupported source pixel format: {format_}")
        source_stride = width * source_bytes
        if len(pixels) < source_stride * height:
            raise ArgumentException("Pixel buffer is smaller than the rectangle")

        bytes_per_pixel = self._bpp // 8
        row_bytes = width * bytes_per_pixel
        # The whole rectangle in one native call, then one write per row (or
        # one write in all when the rows are back to back on the monitor too)
        converted = bytearray(row_bytes * height)
        _convert_row(pixels, converted, format_, self._bpp, width * height)
        view = memoryview(converted)
        if x == 0 and row_bytes == self._stride:
            os.pwrite(self._fb, view, y * self._stride)
            return
        for r in range(height):
            os.pwrite(self._fb, view[r * row_bytes:(r + 1) * row_bytes], (y + r) * self._stride + x * bytes_per_pixel)