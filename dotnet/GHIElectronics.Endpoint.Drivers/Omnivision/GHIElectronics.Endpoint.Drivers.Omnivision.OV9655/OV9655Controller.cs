// OmniVision OV9655 camera (1.3 MP, parallel output) for GHI Endpoint's DCMI.
// The board takes the pictures with DcmiController; this driver sets the camera
// up over I2C (SCCB), as TinyCLR OS's Ov9655 driver, and tells the DCMI how the
// camera's wires behave and what it sends.
//
//     I2cController.Initialize(EPM815.I2c.I2c6);
//     using var gpio = new GpioController(new EPM815.Gpio.Driver());
//     using var dcmi = new DcmiController(EPM815.Dcmi.Dcmi1);
//     using var camera = new OV9655Controller(dcmi, EPM815.I2c.I2c6, gpio,
//         resetPin: EPM815.Gpio.Pin.PA5, powerDownPin: EPM815.Gpio.Pin.PC13);
//     camera.SetResolution(OV9655Controller.Resolution.Vga);   // RGB565, 640 x 480
//     var picture = new byte[dcmi.FrameSize];
//     dcmi.Capture(picture, 1000);

using System;
using System.Device.Gpio;
using System.Device.I2c;
using System.Threading;
using GHIElectronics.Endpoint.Devices.Camera;

namespace GHIElectronics.Endpoint.Drivers.Omnivision.OV9655 {
    /// <summary>The OmniVision OV9655 camera on the DCMI</summary>
    public class OV9655Controller : IDisposable {
        /// <summary>7-bit I2C address of the OV9655 (0x60 in 8-bit form)</summary>
        public const byte DefaultAddress = 0x30;

        /// <summary>The picture sizes</summary>
        public enum Resolution {
            /// <summary>640 x 480, RGB565</summary>
            Vga = 0,
        }

        // Registers
        private const byte Pid = 0x0A, Ver = 0x0B, Com7 = 0x12, Clkrc = 0x11;

        // The frame rate at the table's clock divider (CLKRC 1) per Hz of the camera clock:
        // 20 frames per second at 16 MHz, measured on EPM815 Dev
        private const double FramesPerSecondPerHz = 20.0 / 16_000_000;
        private const int TableClockDivider = 1;

        // VGA RGB565, from TinyCLR OS's Ov9655 driver (register, value). One change:
        // DBLV (0x6B) is 0x4A, not 0x5A: 0x5A bypasses the camera's internal 1.8 V
        // regulator, which turns the camera off on modules that do not feed 1.8 V
        // (it answers again only after a power cycle).
        private static readonly byte[] Vga = {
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
        };

        private readonly DcmiController dcmi;
        private readonly I2cDevice i2c;
        private readonly GpioController gpio;
        private readonly int resetPin, powerDownPin;
        private readonly int clock;
        private bool disposed;

        /// <summary>
        /// Powers the camera up and checks that it answers. The I2C bus must be
        /// initialized (I2cController.Initialize).
        /// </summary>
        /// <param name="dcmi">The DCMI the camera is connected to.</param>
        /// <param name="i2cBus">The I2C bus of the camera (for example <c>EPM815.I2c.I2c6</c>).</param>
        /// <param name="gpio">For the reset and power-down pins, if the camera has them.</param>
        /// <param name="resetPin">The camera's reset pin (low = reset), or -1.</param>
        /// <param name="powerDownPin">The camera's power-down pin (high = off), or -1.</param>
        /// <param name="clock">The camera's clock in Hz: 10 to 48 MHz (16 MHz as TinyCLR).</param>
        /// <param name="clockFromBoard">
        /// true: the board gives the camera its clock. false: the camera has its own
        /// oscillator of <paramref name="clock"/> Hz, and the board's clock pin stays free.
        /// </param>
        /// <param name="address">The camera's I2C address.</param>
        public OV9655Controller(DcmiController dcmi, int i2cBus, GpioController gpio = null, int resetPin = -1,
            int powerDownPin = -1, int clock = 16_000_000, bool clockFromBoard = true, byte address = DefaultAddress) {
            ArgumentNullException.ThrowIfNull(dcmi);
            if (clock < 10_000_000 || clock > 48_000_000) {
                throw new ArgumentOutOfRangeException(nameof(clock), "The OV9655 takes a 10 to 48 MHz clock");
            }
            if ((resetPin >= 0 || powerDownPin >= 0) && gpio is null) {
                throw new ArgumentNullException(nameof(gpio), "A GpioController is needed for the reset and power-down pins");
            }
            this.dcmi = dcmi;
            this.gpio = gpio;
            this.resetPin = resetPin;
            this.powerDownPin = powerDownPin;
            this.clock = clock;

            // How the OV9655's wires behave: HSYNC low between lines, VSYNC high
            // between frames, data on the rising edge of PIXCLK, 8 bits
            dcmi.SetActiveSettings(new DcmiSettings {
                HorizontalSyncPolarity = false,
                VerticalSyncPolarity = true,
                PixelClockPolarity = true,
                SynchronizationMode = SynchronizationMode.Hardware,
                ExtendedDataMode = ExtendedDataMode.Extended8bit,
                SourceClock = clockFromBoard ? clock : 0,
            });

            // The clock first: the camera does not answer without it
            dcmi.Enable();
            if (powerDownPin >= 0) {
                gpio.OpenPin(powerDownPin, PinMode.Output, PinValue.Low);
            }
            if (resetPin >= 0) {
                gpio.OpenPin(resetPin, PinMode.Output, PinValue.Low);
                Thread.Sleep(20);
                gpio.Write(resetPin, PinValue.High);
            }
            Thread.Sleep(20);

            this.i2c = I2cDevice.Create(new I2cConnectionSettings(i2cBus, address));
            try {
                int id;
                try {
                    id = this.ChipId;
                }
                catch (System.IO.IOException) {
                    id = 0;
                }
                if (id >> 8 != 0x96) {
                    throw new InvalidOperationException($"No OV9655 answers at address 0x{address:X2} on this I2C bus: check the wiring, the clock and the pins");
                }
                this.WriteRegister(Com7, 0x80);  // reset all registers
                Thread.Sleep(100);
                this.SetResolution(Resolution.Vga);
            }
            catch {
                this.Dispose();
                throw;
            }
        }

        /// <summary>Product and version (registers 0x0A and 0x0B): 0x9656 or 0x9657 for an OV9655</summary>
        public int ChipId => (this.ReadRegister(Pid) << 8) | this.ReadRegister(Ver);

        /// <summary>Sets the camera's picture size, and the DCMI to the same. Not while the DCMI streams.</summary>
        public void SetResolution(Resolution resolution) {
            switch (resolution) {
                case Resolution.Vga:
                    for (var i = 0; i < Vga.Length; i += 2) {
                        this.WriteRegister(Vga[i], Vga[i + 1]);
                        Thread.Sleep(2);
                    }
                    this.dcmi.SetFormat(640, 480, DcmiPixelFormat.Rgb565);
                    break;
                default:
                    throw new ArgumentOutOfRangeException(nameof(resolution));
            }
            this.CurrentResolution = resolution;
        }

        /// <summary>The picture size in use</summary>
        public Resolution CurrentResolution { get; private set; }

        /// <summary>
        /// Pictures per second. The camera divides its clock in whole steps, so it
        /// takes the nearest rate at or below the one asked for, and reading it back
        /// gives that rate: at a 16 MHz clock 20, 10, 6.7, 5 and so on.
        /// </summary>
        public double FrameRate {
            get => this.MaxFrameRate * (TableClockDivider + 1) / ((this.ReadRegister(Clkrc) & 0x3F) + 1);
            set {
                if (value <= 0 || double.IsNaN(value)) {
                    throw new ArgumentOutOfRangeException(nameof(value), "The frame rate must be more than 0");
                }
                // rate = top / (divider + 1); the smallest divider that does not go over value
                var top = this.MaxFrameRate * (TableClockDivider + 1);
                var divider = (int)Math.Ceiling(top / value - 1e-9) - 1;
                divider = Math.Clamp(divider, TableClockDivider, 0x3F);
                this.WriteRegister(Clkrc, (byte)((this.ReadRegister(Clkrc) & 0xC0) | divider));
            }
        }

        // The highest rate: the table's
        private double MaxFrameRate => this.clock * FramesPerSecondPerHz;

        /// <summary>Puts the camera in power-down, stops the board's camera clock, and frees the pins</summary>
        public void Dispose() {
            if (this.disposed) {
                return;
            }
            this.disposed = true;
            if (this.powerDownPin >= 0 && this.gpio.IsPinOpen(this.powerDownPin)) {
                this.gpio.Write(this.powerDownPin, PinValue.High);
                this.gpio.ClosePin(this.powerDownPin);
            }
            if (this.resetPin >= 0 && this.gpio.IsPinOpen(this.resetPin)) {
                this.gpio.ClosePin(this.resetPin);
            }
            this.i2c?.Dispose();
            this.dcmi.Disable();
            GC.SuppressFinalize(this);
        }

        // SCCB: a write, then a separate read (no repeated start)
        private byte ReadRegister(byte register) {
            this.i2c.WriteByte(register);
            return this.i2c.ReadByte();
        }

        private void WriteRegister(byte register, byte value) => this.i2c.Write(stackalloc byte[] { register, value });
    }
}
