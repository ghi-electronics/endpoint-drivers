// Everest Semiconductor ES8311 mono audio codec (DAC + ADC) for GHI Endpoint.
// The board sends audio over I2S (SAI); this driver sets the codec up over I2C.
//
// Ported from Espressif's esp_codec_dev (device/es8311/es8311.c),
// Copyright 2023 Espressif Systems (Shanghai) CO LTD, Apache-2.0
// (http://www.apache.org/licenses/LICENSE-2.0). Changed for .NET: the I2C and
// GPIO calls, the API, and the volume mapping of esp_codec_dev moved here.
//
//     using var gpio = new GpioController(new EPM815.Gpio.Driver());
//     using var codec = new ES8311Controller(EPM815.I2c.I2c4, gpio: gpio, paPin: EPM815.Gpio.Pin.PF14);
//     codec.Configure(sampleRate: 48000);   // MCLK = 256 x 48 kHz from the board
//     codec.Enable(true);                    // codec on, amplifier on, unmuted
//     codec.Volume = 70;                     // 0 to 100

using System;
using System.Device.Gpio;
using System.Device.I2c;

namespace GHIElectronics.Endpoint.Drivers.Everest.ES8311 {
    public class ES8311Controller : IDisposable {
        /// <summary>7-bit I2C address with CE low (0x30 in 8-bit form). CE high: 0x19.</summary>
        public const byte DefaultAddress = 0x18;

        // Registers
        private const byte Reset00 = 0x00, Clk01 = 0x01, Clk02 = 0x02, Clk03 = 0x03, Clk04 = 0x04, Clk05 = 0x05,
            Clk06 = 0x06, Clk07 = 0x07, Clk08 = 0x08, SdpIn09 = 0x09, SdpOut0A = 0x0A, System0B = 0x0B,
            System0C = 0x0C, System0D = 0x0D, System0E = 0x0E, System10 = 0x10, System11 = 0x11, System12 = 0x12,
            System13 = 0x13, System14 = 0x14, Adc15 = 0x15, Adc16 = 0x16, Adc17 = 0x17, Adc1B = 0x1B, Adc1C = 0x1C,
            Dac31 = 0x31, Dac32 = 0x32, Dac37 = 0x37, Gpio44 = 0x44, Gp45 = 0x45, ChipId1 = 0xFD, ChipId2 = 0xFE;

        // Clock coefficients: mclk, rate, pre_div, pre_multi, adc_div, dac_div, fs_mode, lrck_h, lrck_l, bclk_div, adc_osr, dac_osr
        private static readonly uint[][] Coefficients = {
            // 8k
            new uint[] { 12288000, 8000, 0x06, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 18432000, 8000, 0x03, 0x02, 0x03, 0x03, 0x00, 0x05, 0xff, 0x18, 0x10, 0x20 },
            new uint[] { 16384000, 8000, 0x08, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 8192000, 8000, 0x04, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 6144000, 8000, 0x03, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 4096000, 8000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 3072000, 8000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 2048000, 8000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 1536000, 8000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 1024000, 8000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            // 11.025k
            new uint[] { 11289600, 11025, 0x04, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 5644800, 11025, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 2822400, 11025, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 1411200, 11025, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            // 12k
            new uint[] { 12288000, 12000, 0x04, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 6144000, 12000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 3072000, 12000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 1536000, 12000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            // 16k
            new uint[] { 12288000, 16000, 0x03, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 18432000, 16000, 0x03, 0x02, 0x03, 0x03, 0x00, 0x02, 0xff, 0x0c, 0x10, 0x20 },
            new uint[] { 16384000, 16000, 0x04, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 8192000, 16000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 6144000, 16000, 0x03, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 4096000, 16000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 3072000, 16000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 2048000, 16000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 1536000, 16000, 0x03, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            new uint[] { 1024000, 16000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20 },
            // 22.05k
            new uint[] { 11289600, 22050, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 5644800, 22050, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 2822400, 22050, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 1411200, 22050, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            // 24k
            new uint[] { 12288000, 24000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 18432000, 24000, 0x03, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 6144000, 24000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 3072000, 24000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 1536000, 24000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            // 32k
            new uint[] { 12288000, 32000, 0x03, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 18432000, 32000, 0x03, 0x04, 0x03, 0x03, 0x00, 0x02, 0xff, 0x0c, 0x10, 0x10 },
            new uint[] { 16384000, 32000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 8192000, 32000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 6144000, 32000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 4096000, 32000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 3072000, 32000, 0x03, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 2048000, 32000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 1536000, 32000, 0x03, 0x08, 0x01, 0x01, 0x01, 0x00, 0x7f, 0x02, 0x10, 0x10 },
            new uint[] { 1024000, 32000, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            // 44.1k
            new uint[] { 11289600, 44100, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 5644800, 44100, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 2822400, 44100, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 1411200, 44100, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            // 48k
            new uint[] { 12288000, 48000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 18432000, 48000, 0x03, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 6144000, 48000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 3072000, 48000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 1536000, 48000, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            // 64k
            new uint[] { 12288000, 64000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 18432000, 64000, 0x03, 0x04, 0x03, 0x03, 0x01, 0x01, 0x7f, 0x06, 0x10, 0x10 },
            new uint[] { 16384000, 64000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 8192000, 64000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 6144000, 64000, 0x01, 0x04, 0x03, 0x03, 0x01, 0x01, 0x7f, 0x06, 0x10, 0x10 },
            new uint[] { 4096000, 64000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 3072000, 64000, 0x01, 0x08, 0x03, 0x03, 0x01, 0x01, 0x7f, 0x06, 0x10, 0x10 },
            new uint[] { 2048000, 64000, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 1536000, 64000, 0x01, 0x08, 0x01, 0x01, 0x01, 0x00, 0xbf, 0x03, 0x18, 0x18 },
            new uint[] { 1024000, 64000, 0x01, 0x08, 0x01, 0x01, 0x01, 0x00, 0x7f, 0x02, 0x10, 0x10 },
            // 88.2k
            new uint[] { 11289600, 88200, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 5644800, 88200, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 2822400, 88200, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 1411200, 88200, 0x01, 0x08, 0x01, 0x01, 0x01, 0x00, 0x7f, 0x02, 0x10, 0x10 },
            // 96k
            new uint[] { 24576000, 96000, 0x02, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 12288000, 96000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 18432000, 96000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 6144000, 96000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 3072000, 96000, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10 },
            new uint[] { 1536000, 96000, 0x01, 0x08, 0x01, 0x01, 0x01, 0x00, 0x7f, 0x02, 0x10, 0x10 },
        };

        // DAC volume register: 0x00 = -95.5 dB ... 0xFF = +32 dB
        private const double MinVolumeDb = -95.5, MaxVolumeDb = 32.0;

        private readonly I2cDevice i2c;
        private readonly GpioController gpio;
        private readonly int paPin;
        private readonly bool paActiveHigh;
        private readonly byte[] write2 = new byte[2];
        private readonly byte[] read1 = new byte[1];
        private readonly byte[] address1 = new byte[1];
        private bool useMclk = true;
        private int volume = 70;

        /// <summary>The codec is set up (Configure) and running (Enable(true)).</summary>
        public bool Enabled { get; private set; }

        /// <summary>
        /// Amplifier gain in dB, from the board's amplifier and DAC supply voltages
        /// (20 log(dac / pa) + gain, as esp_codec_dev). The kit's 5 V amplifier and
        /// 3.3 V codec give -3.6 dB. Used by <see cref="Volume"/>.
        /// </summary>
        public double HardwareGainDb { get; set; } = 20 * Math.Log10(3.3 / 5.0);

        /// <param name="i2cBus">I2C bus number (for example EPM815.I2c.I2c4)</param>
        /// <param name="address">7-bit address: 0x18 (CE low) or 0x19</param>
        /// <param name="gpio">for the amplifier enable pin; owned by the caller</param>
        /// <param name="paPin">amplifier enable pin (PA_EN), or -1 when there is none</param>
        /// <param name="paActiveHigh">the amplifier is on when the pin is high</param>
        public ES8311Controller(int i2cBus, byte address = DefaultAddress, GpioController gpio = null, int paPin = -1, bool paActiveHigh = true) {
            this.i2c = I2cDevice.Create(new I2cConnectionSettings(i2cBus, address));
            this.gpio = gpio;
            this.paPin = paPin;
            this.paActiveHigh = paActiveHigh;

            if (paPin >= 0) {
                if (gpio is null) {
                    throw new ArgumentNullException(nameof(gpio), "A GpioController is needed for the amplifier pin");
                }
                gpio.OpenPin(paPin, PinMode.Output);
                this.SetAmplifier(false);
            }
        }

        /// <summary>Chip ID registers 0xFD and 0xFE: 0x8311 for an ES8311</summary>
        public int ChipId => (this.ReadRegister(ChipId1) << 8) | this.ReadRegister(ChipId2);

        /// <summary>
        /// Sets the codec up for I2S, as the board's slave (the board makes MCLK,
        /// bit clock and frame clock). Call before <see cref="Enable"/>.
        /// </summary>
        /// <param name="sampleRate">frame clock in Hz</param>
        /// <param name="mclkPerSample">MCLK / sample rate (256 on Endpoint's SAI)</param>
        /// <param name="bitsPerSample">16, 24 or 32</param>
        /// <param name="useMclk">false: the codec makes its clock from the bit clock (no MCLK wire)</param>
        /// <param name="dacReference">put the DAC output on the ADC's right channel (echo-cancel reference)</param>
        public void Configure(int sampleRate, int mclkPerSample = 256, int bitsPerSample = 16, bool useMclk = true, bool dacReference = true) {
            var coefficient = FindCoefficient((uint)(sampleRate * mclkPerSample), (uint)sampleRate)
                ?? throw new ArgumentException($"The ES8311 cannot run {sampleRate} Hz with a {sampleRate * mclkPerSample} Hz MCLK");
            this.useMclk = useMclk;

            // es8311_open
            if (this.ReadRegister(System0D) != 0xFA) {
                this.WriteRegister(System0D, 0xFA);
            }
            // I2C noise immunity; written twice because the first write after power-up can fail
            this.WriteRegister(Gpio44, 0x08, retry: true);
            this.WriteRegister(Gpio44, 0x08);

            this.WriteRegister(Clk01, 0x30);
            this.WriteRegister(Clk02, 0x00);
            this.WriteRegister(Clk03, 0x10);
            this.WriteRegister(Adc16, 0x24);
            this.WriteRegister(Clk04, 0x10);
            this.WriteRegister(Clk05, 0x00);
            this.WriteRegister(System0B, 0x00);
            this.WriteRegister(System0C, 0x00);
            this.WriteRegister(System10, 0x1F);
            this.WriteRegister(System11, 0x7F);
            this.WriteRegister(Reset00, 0x80);

            this.WriteRegister(Reset00, (byte)(this.ReadRegister(Reset00) & 0xBF)); // slave
            this.WriteRegister(Clk01, this.ClockManager01());                         // MCLK source, not inverted
            this.WriteRegister(Clk06, (byte)(this.ReadRegister(Clk06) & ~0x20));     // SCLK not inverted

            this.WriteRegister(System13, 0x10);
            this.WriteRegister(Adc1B, 0x0A);
            this.WriteRegister(Adc1C, 0x6A);
            // 0x58: ADC left = microphone, ADC right = DAC output (reference)
            this.WriteRegister(Gpio44, (byte)(dacReference ? 0x58 : 0x08));

            // es8311_set_fs: bits, I2S format, clocks
            var dacInterface = this.ReadRegister(SdpIn09);
            var adcInterface = this.ReadRegister(SdpOut0A);
            switch (bitsPerSample) {
                case 16:
                    dacInterface |= 0x0C;
                    adcInterface |= 0x0C;
                    break;
                case 24:
                    dacInterface &= unchecked((byte)~0x1C);
                    adcInterface &= unchecked((byte)~0x1C);
                    break;
                case 32:
                    dacInterface |= 0x10;
                    adcInterface |= 0x10;
                    break;
                default:
                    throw new ArgumentOutOfRangeException(nameof(bitsPerSample), "16, 24 or 32");
            }
            dacInterface &= 0xFC; // I2S
            adcInterface &= 0xFC;
            this.WriteRegister(SdpIn09, dacInterface);
            this.WriteRegister(SdpOut0A, adcInterface);

            this.ConfigureClocks(coefficient, sampleRate);
        }

        /// <summary>Turns the DAC and ADC on (unmuted, amplifier on) or off (low power)</summary>
        public void Enable(bool enable) {
            if (enable == this.Enabled) {
                return;
            }
            if (enable) {
                this.Start();
                this.SetAmplifier(true);
                this.Mute = false;
                this.Volume = this.volume;
            }
            else {
                this.Mute = true;
                this.SetAmplifier(false);
                this.Suspend();
            }
            this.Enabled = enable;
        }

        /// <summary>Output volume 0 to 100 (esp_codec_dev's curve: 0 = off, 1..100 = -50..0 dB)</summary>
        public int Volume {
            get => this.volume;
            set {
                if (value < 0 || value > 100) {
                    throw new ArgumentOutOfRangeException(nameof(value), "0 to 100");
                }
                this.volume = value;
                var db = value == 0 ? -96.0 : -50.0 + 50.0 * value / 100.0;
                this.SetVolumeDb(db);
            }
        }

        /// <summary>Output level in dB at the speaker (the amplifier's gain is taken off)</summary>
        public void SetVolumeDb(double db) {
            db -= this.HardwareGainDb;
            int register;
            if (db >= MaxVolumeDb) {
                register = 0xFF;
            }
            else if (db <= MinVolumeDb) {
                register = 0x00;
            }
            else {
                register = (int)((db - MinVolumeDb) * 255.0 / (MaxVolumeDb - MinVolumeDb));
            }
            this.WriteRegister(Dac32, (byte)register);
        }

        /// <summary>Mutes the DAC (the codec keeps running)</summary>
        public bool Mute {
            set {
                var v = (byte)(this.ReadRegister(Dac31) & 0x9F);
                this.WriteRegister(Dac31, (byte)(value ? v | 0x60 : v));
            }
        }

        /// <summary>The codec's own microphone input gain, 0 to 42 dB in 6 dB steps</summary>
        public void SetMicrophoneGainDb(double db) {
            var step = db < 6 ? 0 : db >= 42 ? 7 : (int)(db / 6);
            this.WriteRegister(Adc16, (byte)step);
        }

        public byte ReadRegister(byte register) {
            this.address1[0] = register;
            this.i2c.WriteRead(this.address1, this.read1);
            return this.read1[0];
        }

        public void WriteRegister(byte register, byte value) => this.WriteRegister(register, value, retry: false);

        private void WriteRegister(byte register, byte value, bool retry) {
            this.write2[0] = register;
            this.write2[1] = value;
            try {
                this.i2c.Write(this.write2);
            }
            catch (System.IO.IOException) when (retry) {
                this.i2c.Write(this.write2);
            }
        }

        private static uint[] FindCoefficient(uint mclk, uint rate) {
            foreach (var c in Coefficients) {
                if (c[0] == mclk && c[1] == rate) {
                    return c;
                }
            }
            return null;
        }

        private byte ClockManager01() {
            var v = 0x3F;
            if (!this.useMclk) {
                v |= 0x80; // internal MCLK from SCLK
            }
            return (byte)v;
        }

        private void ConfigureClocks(uint[] c, int sampleRate) {
            uint preDiv = c[2], preMulti = c[3], adcDiv = c[4], dacDiv = c[5], fsMode = c[6], lrckH = c[7], lrckL = c[8], bclkDiv = c[9], adcOsr = c[10], dacOsr = c[11];

            var v = this.ReadRegister(Clk02) & 0x07;
            v |= (int)(preDiv - 1) << 5;
            var multiplier = preMulti switch { 2 => 1, 4 => 2, 8 => 3, _ => 0 };
            if (!this.useMclk) {
                multiplier = sampleRate == 8000 ? 2 : 3;
            }
            v |= multiplier << 3;
            this.WriteRegister(Clk02, (byte)v);

            this.WriteRegister(Clk05, (byte)(((adcDiv - 1) << 4) | (dacDiv - 1)));

            v = this.ReadRegister(Clk03) & 0x80;
            v |= (int)(fsMode << 6) | (int)adcOsr;
            this.WriteRegister(Clk03, (byte)v);

            v = this.ReadRegister(Clk04) & 0x80;
            v |= (int)dacOsr;
            this.WriteRegister(Clk04, (byte)v);

            v = this.ReadRegister(Clk07) & 0xC0;
            v |= (int)lrckH;
            this.WriteRegister(Clk07, (byte)v);

            this.WriteRegister(Clk08, (byte)lrckL);

            v = this.ReadRegister(Clk06) & 0xE0;
            v |= (int)(bclkDiv < 19 ? bclkDiv - 1 : bclkDiv);
            this.WriteRegister(Clk06, (byte)v);
        }

        // es8311_start in DAC mode, as the kit: the ADC's serial output stays off, so
        // it cannot fight the ES7210 if both data outputs share one wire
        private void Start() {
            this.WriteRegister(Reset00, 0x80); // slave
            this.WriteRegister(Clk01, this.ClockManager01());

            var dacInterface = (byte)(this.ReadRegister(SdpIn09) & 0xBF);
            this.WriteRegister(SdpIn09, dacInterface);

            this.WriteRegister(Adc17, 0xBF);
            this.WriteRegister(System0E, 0x02);
            this.WriteRegister(System12, 0x00);
            this.WriteRegister(System14, 0x1A);
            this.WriteRegister(System14, (byte)(this.ReadRegister(System14) & ~0x40)); // analog microphone
            this.WriteRegister(System0D, 0x01);
            this.WriteRegister(Adc15, 0x40);
            this.WriteRegister(Dac37, 0x08);
            this.WriteRegister(Gp45, 0x00);
        }

        private void Suspend() {
            this.WriteRegister(Dac32, 0x00);
            this.WriteRegister(Adc17, 0x00);
            this.WriteRegister(System0E, 0xFF);
            this.WriteRegister(System12, 0x02);
            this.WriteRegister(System14, 0x00);
            this.WriteRegister(System0D, 0xFA);
            this.WriteRegister(Adc15, 0x00);
            this.WriteRegister(Clk02, 0x10);
            this.WriteRegister(Reset00, 0x00);
            this.WriteRegister(Reset00, 0x1F);
            this.WriteRegister(Clk01, 0x30);
            this.WriteRegister(Clk01, 0x00);
            this.WriteRegister(Gp45, 0x00);
            this.WriteRegister(System0D, 0xFC);
            this.WriteRegister(Clk02, 0x00);
        }

        private void SetAmplifier(bool on) {
            if (this.paPin >= 0) {
                this.gpio.Write(this.paPin, on == this.paActiveHigh ? PinValue.High : PinValue.Low);
            }
        }

        public void Dispose() {
            try {
                if (this.Enabled) {
                    this.Enable(false);
                }
            }
            catch (System.IO.IOException) {
                // the codec may be gone (unpowered); still free the pins
            }
            if (this.paPin >= 0 && this.gpio.IsPinOpen(this.paPin)) {
                this.gpio.ClosePin(this.paPin);
            }
            this.i2c.Dispose();
        }
    }
}
