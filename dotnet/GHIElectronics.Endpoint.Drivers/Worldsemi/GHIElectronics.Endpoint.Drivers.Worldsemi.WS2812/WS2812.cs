// Worldsemi WS2812 (NeoPixel) LED driver for GHI Endpoint. A strip or panel
// of any width and height is a display: WS2812Controller inherits from
// GHIElectronics.Endpoint.Devices.Display.DisplayController, so applications
// draw with the same Enable / Flush pattern as any other display. A strip of
// 32 LEDs is 32 x 1, an 8 x 8 panel is 8 x 8. The LED data timing is played
// by DigitalSignal, so it is exact whatever the program is doing.
//
//     var gpio = new GpioController(new EPM815.Gpio.Driver());
//     using var leds = new WS2812Controller(gpio.OpenPin(EPM815.Gpio.Pin.PH10), 8, 8);
//     leds.Brightness = 0.1;
//     leds.Enable();
//     leds.Flush(rgb565Bytes);   // 8 * 8 * 2 bytes

using System;
using System.Device.Gpio;

using GHIElectronics.Endpoint.Devices.Display;
using GHIElectronics.Endpoint.Devices.Signals;

// Alias to the same System.Drawing.Imaging.PixelFormat type the base class uses.
using PixelFormat = System.Drawing.Imaging.PixelFormat;

#pragma warning disable CA1416  // System.Drawing.Imaging.PixelFormat is Windows-annotated; we only use the int values.

namespace GHIElectronics.Endpoint.Drivers.Worldsemi.WS2812 {
    /// <summary>
    /// Worldsemi WS2812 (NeoPixel) LEDs: a strip or panel of any width and
    /// height, driven from one of the pins DigitalSignal supports. Call
    /// <see cref="Enable"/> after construction, then
    /// <see cref="DisplayController.Flush(ReadOnlySpan{byte})"/> to show pixels.
    /// One pin drives up to <see cref="MaximumLedCount"/> LEDs.
    /// </summary>
    public class WS2812Controller : DisplayController {
        // WS2812 bit timing, in nanoseconds
        private const long ZeroHigh = 400;
        private const long ZeroLow = 850;
        private const long OneHigh = 800;
        private const long OneLow = 450;
        // Low time that ends a frame and makes the LEDs show it
        private const long ResetLow = 300_000;
        // 24 bits per LED, a high and a low time each
        private const int DurationsPerLed = 48;

        private static readonly TimeSpan FrameTimeout = TimeSpan.FromSeconds(1);

        private readonly DigitalSignal signal;
        private readonly int width;
        private readonly int height;
        private readonly byte[] pixels;          // red, green, blue per pixel, row by row
        private readonly int[] chainToPixel;     // which pixel each LED in the chain shows
        private readonly long[] durations;
        private bool useBgrPanel;
        private bool isEnabled;
        private bool disposed;
        private double brightness = 1.0;

        /// <summary>
        /// Open the LEDs. <paramref name="width"/> x <paramref name="height"/>
        /// is the size of the strip or panel: 32 x 1 is a strip of 32 LEDs.
        /// The pin must be one DigitalSignal supports; it is used by this
        /// controller until <see cref="Dispose"/>, then it is a normal pin again.
        /// </summary>
        public WS2812Controller(GpioPin pin, int width, int height) {
            ArgumentNullException.ThrowIfNull(pin);
            if (width <= 0) throw new ArgumentOutOfRangeException(nameof(width), "Width must be at least 1.");
            if (height <= 0) throw new ArgumentOutOfRangeException(nameof(height), "Height must be at least 1.");

            this.signal = new DigitalSignal(pin);
            this.MaximumLedCount = this.signal.Capacity / DurationsPerLed;
            if (width * height > this.MaximumLedCount) {
                this.signal.Dispose();
                throw new ArgumentException($"{width} x {height} is {width * height} LEDs; one pin drives up to {this.MaximumLedCount}.");
            }

            this.width = width;
            this.height = height;
            this.pixels = new byte[width * height * 3];
            this.chainToPixel = new int[width * height];
            this.durations = new long[width * height * DurationsPerLed + 1];   // plus the reset time
            this.SetDataAccessControl(false, false, false, false);
        }

        public override int Width => this.width;
        public override int Height => this.height;
        public override bool IsEnabled => this.isEnabled;

        /// <summary>The most LEDs one pin can drive.</summary>
        public int MaximumLedCount { get; }

        /// <summary>
        /// Scales every color, from 0.0 (off) to 1.0 (full, the default).
        /// A WS2812 draws up to 60 mA at full white, so a lower brightness
        /// also lowers the power the LEDs need. Takes effect on the next Flush.
        /// </summary>
        public double Brightness {
            get => this.brightness;
            set {
                if (value < 0.0 || value > 1.0) throw new ArgumentOutOfRangeException(nameof(value), "Brightness is from 0.0 to 1.0.");
                this.brightness = value;
            }
        }

        /// <summary>
        /// Tells the controller how the LEDs are chained, the same way the SPI
        /// displays set their scan direction. With all false, the first LED is
        /// the top-left pixel and the chain runs left to right, then top to bottom.
        /// </summary>
        /// <param name="swapRowColumn">The chain runs top to bottom first, one column after the other.</param>
        /// <param name="invertRow">The chain starts at the bottom: rows run bottom to top.</param>
        /// <param name="invertColumn">The chain starts at the right: columns run right to left.</param>
        /// <param name="useBgrPanel">Red and blue are swapped, for LEDs that take blue where red is expected.</param>
        /// <param name="zigzag">Every second row (or column, with <paramref name="swapRowColumn"/>) runs the other way, as on many flexible panels.</param>
        public void SetDataAccessControl(bool swapRowColumn, bool invertRow, bool invertColumn, bool useBgrPanel, bool zigzag = false) {
            for (var led = 0; led < this.chainToPixel.Length; led++) {
                int row, column;
                if (swapRowColumn) {
                    column = led / this.height;
                    row = led % this.height;
                    if (zigzag && column % 2 == 1) row = this.height - 1 - row;
                }
                else {
                    row = led / this.width;
                    column = led % this.width;
                    if (zigzag && row % 2 == 1) column = this.width - 1 - column;
                }
                if (invertRow) row = this.height - 1 - row;
                if (invertColumn) column = this.width - 1 - column;
                this.chainToPixel[led] = row * this.width + column;
            }
            this.useBgrPanel = useBgrPanel;
        }

        /// <summary>Turns the LEDs on, showing the last pixels flushed (all off at first).</summary>
        public override void Enable() {
            this.ThrowIfDisposed();
            this.isEnabled = true;
            this.Send();
        }

        /// <summary>Turns every LED off. The pixels are kept for the next <see cref="Enable"/>.</summary>
        public override void Disable() {
            if (!this.isEnabled || this.disposed) return;
            this.isEnabled = false;
            this.Send();
        }

        /// <summary>
        /// Updates a region of the LEDs. The source is
        /// <see cref="PixelFormat.Format16bppRgb565"/> or
        /// <see cref="PixelFormat.Format24bppRgb"/> (blue, green, red bytes).
        /// Returns when the LEDs show the new frame.
        /// </summary>
        public override void Flush(ReadOnlySpan<byte> pixels, PixelFormat format, int x, int y, int width, int height) {
            this.ThrowIfDisposed();
            var bytesPerPixel = format switch {
                PixelFormat.Format16bppRgb565 => 2,
                PixelFormat.Format24bppRgb => 3,
                _ => throw new NotSupportedException("WS2812Controller supports Format16bppRgb565 and Format24bppRgb."),
            };
            if (x < 0 || y < 0 || width <= 0 || height <= 0 || x + width > this.width || y + height > this.height) {
                throw new ArgumentException("Flush region outside the LEDs.");
            }
            if (pixels.Length < width * height * bytesPerPixel) {
                throw new ArgumentException("Pixel buffer is smaller than the region.");
            }

            for (var row = 0; row < height; row++) {
                for (var column = 0; column < width; column++) {
                    var source = (row * width + column) * bytesPerPixel;
                    var target = ((y + row) * this.width + x + column) * 3;
                    if (bytesPerPixel == 2) {
                        var value = pixels[source] | (pixels[source + 1] << 8);
                        var red = (value >> 11) & 0x1F;
                        var green = (value >> 5) & 0x3F;
                        var blue = value & 0x1F;
                        this.pixels[target] = (byte)((red << 3) | (red >> 2));
                        this.pixels[target + 1] = (byte)((green << 2) | (green >> 4));
                        this.pixels[target + 2] = (byte)((blue << 3) | (blue >> 2));
                    }
                    else {
                        this.pixels[target] = pixels[source + 2];
                        this.pixels[target + 1] = pixels[source + 1];
                        this.pixels[target + 2] = pixels[source];
                    }
                }
            }

            if (this.isEnabled) this.Send();
        }

        public override void Dispose() {
            if (this.disposed) return;
            try {
                this.Disable();
            }
            catch {
                // Closing anyway
            }
            this.signal.Dispose();
            this.disposed = true;
            GC.SuppressFinalize(this);
        }

        // Plays one frame: the reset low time, then 24 bits per LED, green,
        // red, blue, most significant bit first. The last low time is left
        // out: the pin stays low after the signal, which ends the frame.
        private void Send() {
            var scale = this.isEnabled ? (int)Math.Round(this.brightness * 256) : 0;
            var index = 0;
            this.durations[index++] = ResetLow;
            for (var led = 0; led < this.chainToPixel.Length; led++) {
                var pixel = this.chainToPixel[led] * 3;
                var red = this.pixels[pixel] * scale >> 8;
                var green = this.pixels[pixel + 1] * scale >> 8;
                var blue = this.pixels[pixel + 2] * scale >> 8;
                if (this.useBgrPanel) (red, blue) = (blue, red);
                index = this.Encode(green, index);
                index = this.Encode(red, index);
                index = this.Encode(blue, index);
            }

            this.signal.Generate(this.durations.AsSpan(0, index - 1), PinValue.Low);
            if (!this.signal.WaitForFinished(FrameTimeout)) {
                this.signal.Abort();
                throw new TimeoutException("The LED frame did not finish.");
            }
        }

        private int Encode(int value, int index) {
            for (var bit = 0x80; bit != 0; bit >>= 1) {
                var one = (value & bit) != 0;
                this.durations[index++] = one ? OneHigh : ZeroHigh;
                this.durations[index++] = one ? OneLow : ZeroLow;
            }
            return index;
        }

        private void ThrowIfDisposed() => ObjectDisposedException.ThrowIf(this.disposed, this);
    }
}
