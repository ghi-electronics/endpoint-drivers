// Everest Semiconductor ES7210 4-channel microphone ADC for GHI Endpoint.
// The board receives audio over I2S/TDM (SAI); this driver sets the ADC up over I2C.
//
// Ported from Espressif's esp_codec_dev (device/es7210/es7210.c),
// Copyright 2023 Espressif Systems (Shanghai) CO LTD, Apache-2.0
// (http://www.apache.org/licenses/LICENSE-2.0). Changed for .NET: the I2C
// calls and the API.
//
// With 3 or 4 microphones on, the ES7210 sends them in TDM slots 0 to 3 on
// one data line; with 1 or 2 it sends standard I2S (left/right).
//
//     using var adc = new ES7210Controller(EPM815.I2c.I2c4);
//     adc.Configure(sampleRate: 48000);     // all 4 inputs, TDM, 16 bits
//     adc.SetGainDb(30);                     // as the LAFVIN kit
//     adc.Enable(true);

using System;
using System.Device.I2c;

namespace GHIElectronics.Endpoint.Drivers.Everest.ES7210 {
    public class ES7210Controller : IDisposable {
        /// <summary>7-bit I2C address with AD1 = 0, AD0 = 1 (0x82 in 8-bit form, as the LAFVIN kit). Others: 0x40 to 0x43.</summary>
        public const byte DefaultAddress = 0x41;

        [Flags]
        public enum Microphones {
            Mic1 = 0x01,
            Mic2 = 0x02,
            Mic3 = 0x04,
            Mic4 = 0x08,
            All = Mic1 | Mic2 | Mic3 | Mic4,
        }

        // Registers
        private const byte Reset00 = 0x00, ClockOff01 = 0x01, MainClock02 = 0x02, MasterClock03 = 0x03, LrckDivH04 = 0x04,
            LrckDivL05 = 0x05, PowerDown06 = 0x06, Osr07 = 0x07, ModeConfig08 = 0x08, TimeControl0_09 = 0x09,
            TimeControl1_0A = 0x0A, SdpInterface1_11 = 0x11, SdpInterface2_12 = 0x12, Adc34MuteRange14 = 0x14,
            Adc12MuteRange15 = 0x15, Adc34Hpf2_20 = 0x20, Adc34Hpf1_21 = 0x21, Adc12Hpf1_22 = 0x22, Adc12Hpf2_23 = 0x23,
            Analog40 = 0x40, Mic12Bias41 = 0x41, Mic34Bias42 = 0x42, Mic1Gain43 = 0x43, Mic1Power47 = 0x47,
            Mic2Power48 = 0x48, Mic3Power49 = 0x49, Mic4Power4A = 0x4A, Mic12Power4B = 0x4B, Mic34Power4C = 0x4C,
            ChipId1 = 0x3D, ChipId2 = 0x3E;

        private readonly I2cDevice i2c;
        private readonly byte[] write2 = new byte[2];
        private readonly byte[] read1 = new byte[1];
        private readonly byte[] address1 = new byte[1];
        private Microphones microphones = Microphones.All;
        private byte gain = 10; // 30 dB
        private byte clockOffRegister;
        private bool configured;

        /// <summary>The ADC is set up (Configure) and running (Enable(true)).</summary>
        public bool Enabled { get; private set; }

        /// <param name="i2cBus">I2C bus number (for example EPM815.I2c.I2c4)</param>
        /// <param name="address">7-bit address, 0x40 to 0x43</param>
        public ES7210Controller(int i2cBus, byte address = DefaultAddress) =>
            this.i2c = I2cDevice.Create(new I2cConnectionSettings(i2cBus, address));

        /// <summary>Chip ID registers 0x3D and 0x3E: 0x7210 for an ES7210</summary>
        public int ChipId => (this.ReadRegister(ChipId1) << 8) | this.ReadRegister(ChipId2);

        /// <summary>
        /// Sets the ADC up as the board's slave (the board makes MCLK, bit clock
        /// and frame clock), I2S format. Call before <see cref="Enable"/>.
        /// </summary>
        /// <param name="sampleRate">frame clock in Hz (any rate with MCLK = 256 x rate)</param>
        /// <param name="microphones">inputs to turn on; 3 or 4 inputs use TDM</param>
        /// <param name="bitsPerSample">bits per TDM slot or I2S channel: 16, 24 or 32</param>
        public void Configure(int sampleRate = 48000, Microphones microphones = Microphones.All, int bitsPerSample = 16) {
            if (microphones == 0) {
                throw new ArgumentException("Turn on at least one microphone", nameof(microphones));
            }
            this.microphones = microphones;

            // es7210_open (slave mode: the clock dividers follow MCLK, as on the kit)
            this.WriteRegister(Reset00, 0xFF);
            this.WriteRegister(Reset00, 0x41);
            this.WriteRegister(ClockOff01, 0x3F);
            this.WriteRegister(TimeControl0_09, 0x30); // chip state cycle
            this.WriteRegister(TimeControl1_0A, 0x30); // power-on state cycle
            this.WriteRegister(Adc12Hpf2_23, 0x2A);    // high-pass filters
            this.WriteRegister(Adc12Hpf1_22, 0x0A);
            this.WriteRegister(Adc34Hpf2_20, 0x0A);
            this.WriteRegister(Adc34Hpf1_21, 0x2A);
            this.UpdateRegister(ModeConfig08, 0x01, 0x00); // slave
            this.WriteRegister(Analog40, 0x43);            // VDDA 3.3 V, VMID 5 kOhm start
            this.WriteRegister(Mic12Bias41, 0x70);         // microphone bias 2.87 V
            this.WriteRegister(Mic34Bias42, 0x70);
            this.WriteRegister(Osr07, 0x20);
            this.WriteRegister(MainClock02, 0xC1);         // DLL, doubler, divide by 1; clears the state
            this.SelectMicrophones();
            this.SetGainDb(30);
            this.clockOffRegister = this.ReadRegister(ClockOff01);

            // es7210_set_fs: bits, I2S format (the sample rate needs nothing in slave mode)
            var iface = (byte)(this.ReadRegister(SdpInterface1_11) & 0x1F);
            iface |= bitsPerSample switch {
                16 => 0x60,
                24 => 0x00,
                32 => 0x80,
                _ => throw new ArgumentOutOfRangeException(nameof(bitsPerSample), "16, 24 or 32"),
            };
            iface &= 0xFC; // I2S
            this.WriteRegister(SdpInterface1_11, iface);

            _ = sampleRate; // kept for the API: slave mode needs no rate setting
            this.configured = true;
        }

        /// <summary>Turns the microphones and ADC on or off (low power)</summary>
        public void Enable(bool enable) {
            if (!this.configured) {
                throw new InvalidOperationException("Call Configure first");
            }
            if (enable == this.Enabled) {
                return;
            }
            if (enable) {
                this.WriteRegister(ClockOff01, this.clockOffRegister);
                this.WriteRegister(PowerDown06, 0x00);
                this.WriteRegister(Analog40, 0x43);
                this.WriteRegister(Mic1Power47, 0x08);
                this.WriteRegister(Mic2Power48, 0x08);
                this.WriteRegister(Mic3Power49, 0x08);
                this.WriteRegister(Mic4Power4A, 0x08);
                this.SelectMicrophones();
                this.WriteRegister(Analog40, 0x43);
                this.WriteRegister(Reset00, 0x71);
                this.WriteRegister(Reset00, 0x41);
            }
            else {
                this.WriteRegister(Mic1Power47, 0xFF);
                this.WriteRegister(Mic2Power48, 0xFF);
                this.WriteRegister(Mic3Power49, 0xFF);
                this.WriteRegister(Mic4Power4A, 0xFF);
                this.WriteRegister(Mic12Power4B, 0xFF);
                this.WriteRegister(Mic34Power4C, 0xFF);
                this.WriteRegister(Analog40, 0xC0);
                this.WriteRegister(ClockOff01, 0x7F);
                this.WriteRegister(PowerDown06, 0x07);
            }
            this.Enabled = enable;
        }

        /// <summary>
        /// Analog gain of the turned-on inputs, 0 to 37.5 dB (3 dB steps to 33 dB,
        /// then 34.5, 36 and 37.5 dB)
        /// </summary>
        /// <param name="db">gain in dB</param>
        /// <param name="which">the inputs to change (default: all)</param>
        public void SetGainDb(double db, Microphones which = Microphones.All) {
            this.gain = GainCode(db);
            for (var i = 0; i < 4; i++) {
                var mic = (Microphones)(1 << i);
                if ((this.microphones & mic) != 0 && (which & mic) != 0) {
                    this.UpdateRegister((byte)(Mic1Gain43 + i), 0x0F, this.gain);
                }
            }
        }

        /// <summary>Mutes or unmutes all four ADC channels</summary>
        public bool Mute {
            set {
                var v = (byte)(value ? 0x03 : 0x00);
                this.UpdateRegister(Adc34MuteRange14, 0x03, v);
                this.UpdateRegister(Adc12MuteRange15, 0x03, v);
            }
        }

        public byte ReadRegister(byte register) {
            this.address1[0] = register;
            this.i2c.WriteRead(this.address1, this.read1);
            return this.read1[0];
        }

        public void WriteRegister(byte register, byte value) {
            this.write2[0] = register;
            this.write2[1] = value;
            this.i2c.Write(this.write2);
        }

        private void UpdateRegister(byte register, byte mask, byte value) =>
            this.WriteRegister(register, (byte)((this.ReadRegister(register) & ~mask) | (value & mask)));

        // get_db of esp_codec_dev
        private static byte GainCode(double db) {
            db += 0.5;
            if (db < 33) {
                return (byte)(db < 3 ? 0 : (int)(db / 3));
            }
            return db < 34.5 ? (byte)10 : db < 36 ? (byte)12 : db < 37 ? (byte)13 : (byte)14;
        }

        // es7210_mic_select
        private void SelectMicrophones() {
            for (var i = 0; i < 4; i++) {
                this.UpdateRegister((byte)(Mic1Gain43 + i), 0x10, 0x00);
            }
            this.WriteRegister(Mic12Power4B, 0xFF);
            this.WriteRegister(Mic34Power4C, 0xFF);

            for (var i = 0; i < 4; i++) {
                var mic = (Microphones)(1 << i);
                if ((this.microphones & mic) == 0) {
                    continue;
                }
                var mic12 = i < 2;
                this.UpdateRegister(ClockOff01, (byte)(mic12 ? 0x0B : 0x15), 0x00);
                this.WriteRegister(mic12 ? Mic12Power4B : Mic34Power4C, 0x00);
                this.UpdateRegister((byte)(Mic1Gain43 + i), 0x10, 0x10);
                this.UpdateRegister((byte)(Mic1Gain43 + i), 0x0F, this.gain);
            }

            var count = 0;
            for (var m = (int)this.microphones; m != 0; m >>= 1) {
                count += m & 1;
            }
            this.WriteRegister(SdpInterface2_12, (byte)(count >= 3 ? 0x02 : 0x00)); // TDM with 3 or 4 inputs
        }

        public void Dispose() {
            try {
                if (this.Enabled) {
                    this.Enable(false);
                }
            }
            catch (System.IO.IOException) {
                // the ADC may be gone (unpowered)
            }
            this.i2c.Dispose();
        }
    }
}
