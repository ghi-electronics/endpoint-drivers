"""Worldsemi WS2812 (NeoPixel) LED driver for GHI Endpoint. A strip or panel
of any width and height is a display: WS2812Controller is a subclass of
GHIElectronics.Endpoint.Devices.Display's DisplayController, so applications
draw with the same Enable / Flush pattern as any other display. A strip of 32
LEDs is 32 x 1, an 8 x 8 panel is 8 x 8. The LED data timing is played by
DigitalSignal, so it is exact whatever the program is doing. The same API as
.NET's GHIElectronics.Endpoint.Drivers.Worldsemi.WS2812.

    from GHIElectronics.Endpoint.Pins import EPM815
    from GHIElectronics.Endpoint.Devices.Gpio import GpioController
    from GHIElectronics.Endpoint.Drivers.Worldsemi.WS2812 import WS2812Controller

    gpio = GpioController()
    leds = WS2812Controller(gpio.OpenPin(EPM815.Gpio.Pin.PH10), 8, 8)
    leds.Brightness = 0.1
    leds.Enable()
    leds.Flush(rgb565Bytes)   # 8 * 8 * 2 bytes
"""

from GHIElectronics.Endpoint.Core import (ArgumentException, ArgumentOutOfRangeException, NotSupportedException,
                                          ObjectDisposedException, TimeoutException)
from GHIElectronics.Endpoint.Devices.Display import DisplayController, PixelFormat
from GHIElectronics.Endpoint.Devices.Gpio import PinValue
from GHIElectronics.Endpoint.Devices.Signals import DigitalSignal

__all__ = ["WS2812Controller"]

# WS2812 bit timing, in nanoseconds
_ZERO = (400, 850)
_ONE = (800, 450)
# Low time that ends a frame and makes the LEDs show it
_RESET_LOW = 300000
# 24 bits per LED, a high and a low time each
_DURATIONS_PER_LED = 48
_FRAME_TIMEOUT = 1.0

# The 16 durations of every byte value, most significant bit first
_BYTE_DURATIONS = [tuple(d for bit in range(7, -1, -1) for d in (_ONE if value >> bit & 1 else _ZERO))
                   for value in range(256)]


class WS2812Controller(DisplayController):
    """Worldsemi WS2812 (NeoPixel) LEDs: a strip or panel of any width and
    height, driven from one of the pins DigitalSignal supports. Call Enable
    after construction, then Flush to show pixels. One pin drives up to
    MaximumLedCount LEDs."""

    def __init__(self, pin, width, height):
        """width x height is the size of the strip or panel: 32 x 1 is a strip
        of 32 LEDs. The pin must be one DigitalSignal supports; it is used by
        this controller until Dispose, then it is a normal pin again."""
        if pin is None:
            raise ArgumentException("pin is None")
        if width <= 0:
            raise ArgumentOutOfRangeException("Width must be at least 1.")
        if height <= 0:
            raise ArgumentOutOfRangeException("Height must be at least 1.")

        self._signal = DigitalSignal(pin)
        self._maximum = self._signal.Capacity // _DURATIONS_PER_LED
        if width * height > self._maximum:
            self._signal.Dispose()
            raise ArgumentException(f"{width} x {height} is {width * height} LEDs; one pin drives up to {self._maximum}.")

        self._width = width
        self._height = height
        self._pixels = bytearray(width * height * 3)  # red, green, blue per pixel, row by row
        self._chain_to_pixel = [0] * (width * height)  # which pixel each LED in the chain shows
        self._use_bgr = False
        self._enabled = False
        self._disposed = False
        self._brightness = 1.0
        self.SetDataAccessControl(False, False, False, False)

    @property
    def Width(self):
        return self._width

    @property
    def Height(self):
        return self._height

    @property
    def IsEnabled(self):
        return self._enabled

    @property
    def MaximumLedCount(self):
        """The most LEDs one pin can drive."""
        return self._maximum

    @property
    def Brightness(self):
        """Scales every color, from 0.0 (off) to 1.0 (full, the default). A
        WS2812 draws up to 60 mA at full white, so a lower brightness also
        lowers the power the LEDs need. Takes effect on the next Flush."""
        return self._brightness

    @Brightness.setter
    def Brightness(self, value):
        if value < 0.0 or value > 1.0:
            raise ArgumentOutOfRangeException("Brightness is from 0.0 to 1.0.")
        self._brightness = float(value)

    def SetDataAccessControl(self, swapRowColumn, invertRow, invertColumn, useBgrPanel, zigzag=False):
        """Tells the controller how the LEDs are chained, the same way the SPI
        displays set their scan direction. With all False, the first LED is
        the top-left pixel and the chain runs left to right, then top to bottom.

        swapRowColumn: the chain runs top to bottom first, one column after the other.
        invertRow: the chain starts at the bottom: rows run bottom to top.
        invertColumn: the chain starts at the right: columns run right to left.
        useBgrPanel: red and blue are swapped, for LEDs that take blue where red is expected.
        zigzag: every second row (or column, with swapRowColumn) runs the other way, as on many flexible panels."""
        width, height = self._width, self._height
        for led in range(width * height):
            if swapRowColumn:
                column, row = divmod(led, height)
                if zigzag and column % 2 == 1:
                    row = height - 1 - row
            else:
                row, column = divmod(led, width)
                if zigzag and row % 2 == 1:
                    column = width - 1 - column
            if invertRow:
                row = height - 1 - row
            if invertColumn:
                column = width - 1 - column
            self._chain_to_pixel[led] = row * width + column
        self._use_bgr = bool(useBgrPanel)

    def Enable(self):
        """Turns the LEDs on, showing the last pixels flushed (all off at first)."""
        self._check()
        self._enabled = True
        self._send()

    def Disable(self):
        """Turns every LED off. The pixels are kept for the next Enable."""
        if not self._enabled or self._disposed:
            return
        self._enabled = False
        self._send()

    def _Flush(self, pixels, format_, x, y, width, height):
        """Updates a region of the LEDs. The source is Format16bppRgb565 or
        Format24bppRgb (blue, green, red bytes). Returns when the LEDs show
        the new frame."""
        self._check()
        if format_ == PixelFormat.Format16bppRgb565:
            bytes_per_pixel = 2
        elif format_ == PixelFormat.Format24bppRgb:
            bytes_per_pixel = 3
        else:
            raise NotSupportedException("WS2812Controller supports Format16bppRgb565 and Format24bppRgb.")
        if x < 0 or y < 0 or width <= 0 or height <= 0 or x + width > self._width or y + height > self._height:
            raise ArgumentException("Flush region outside the LEDs.")
        if len(pixels) < width * height * bytes_per_pixel:
            raise ArgumentException("Pixel buffer is smaller than the region.")

        target_pixels = self._pixels
        for row in range(height):
            for column in range(width):
                source = (row * width + column) * bytes_per_pixel
                target = ((y + row) * self._width + x + column) * 3
                if bytes_per_pixel == 2:
                    value = pixels[source] | pixels[source + 1] << 8
                    red = value >> 11 & 0x1F
                    green = value >> 5 & 0x3F
                    blue = value & 0x1F
                    target_pixels[target] = red << 3 | red >> 2
                    target_pixels[target + 1] = green << 2 | green >> 4
                    target_pixels[target + 2] = blue << 3 | blue >> 2
                else:
                    target_pixels[target] = pixels[source + 2]
                    target_pixels[target + 1] = pixels[source + 1]
                    target_pixels[target + 2] = pixels[source]

        if self._enabled:
            self._send()

    def Dispose(self):
        if self._disposed:
            return
        try:
            self.Disable()
        except Exception:
            pass
        self._signal.Dispose()
        self._disposed = True

    def __enter__(self):
        return self

    def __exit__(self, *exception):
        self.Dispose()

    def _check(self):
        if self._disposed:
            raise ObjectDisposedException("WS2812Controller")

    def _send(self):
        # One frame: the reset low time, then 24 bits per LED, green, red,
        # blue, most significant bit first. The last low time is left out:
        # the pin stays low after the signal, which ends the frame.
        scale = round(self._brightness * 256) if self._enabled else 0
        pixels = self._pixels
        durations = [_RESET_LOW]
        for pixel in self._chain_to_pixel:
            pixel *= 3
            red = pixels[pixel] * scale >> 8
            green = pixels[pixel + 1] * scale >> 8
            blue = pixels[pixel + 2] * scale >> 8
            if self._use_bgr:
                red, blue = blue, red
            durations.extend(_BYTE_DURATIONS[green])
            durations.extend(_BYTE_DURATIONS[red])
            durations.extend(_BYTE_DURATIONS[blue])
        durations.pop()

        self._signal.Generate(durations, PinValue.Low)
        if not self._signal.WaitForFinished(_FRAME_TIMEOUT):
            self._signal.Abort()
            raise TimeoutException("The LED frame did not finish.")
