// Nuvoton NAU8822 stereo audio codec (DAC + ADC, headphone and speaker
// drivers, microphone preamplifier) for GHI Endpoint. EPN256 has one on board,
// on I2C2 at 0x1A, wired to its I2S0. The board sends audio over I2S (SAI);
// this driver sets the codec up over I2C. Written from Nuvoton's NAU8822
// datasheet (Rev 3.3).
//
//     I2cController.Initialize(EPN256.I2c.I2c2);
//     using var codec = new NAU8822Controller(EPN256.I2c.I2c2);
//     codec.Configure(sampleRate: 48000);   // MCLK = 256 x 48 kHz from the board
//     codec.Enable(true);                    // codec on, unmuted
//     codec.Volume = 70;                     // 0 to 100
//     codec.SetMicrophoneGainDb(30);

using System;
using System.Device.I2c;
using System.Threading;

namespace GHIElectronics.Endpoint.Drivers.Nuvoton.NAU8822 {
    public class NAU8822Controller : IDisposable {
        /// <summary>The NAU8822's 7-bit I2C address, fixed by the chip (0x34 in 8-bit form)</summary>
        public const byte DefaultAddress = 0x1A;

        // Registers (9-bit values)
        private const byte Reset = 0, Power1 = 1, Power2 = 2, Power3 = 3, AudioInterface = 4, Companding = 5,
            Clock1 = 6, Clock2 = 7, DacControl = 10, LeftDacVolume = 11, RightDacVolume = 12, AdcControl = 14,
            RightSpeakerSubmix = 43, LeftPgaGain = 45, RightPgaGain = 46, LeftAdcBoost = 47, RightAdcBoost = 48,
            OutputControl = 49, LeftHeadphoneVolume = 52, RightHeadphoneVolume = 53, LeftSpeakerVolume = 54,
            RightSpeakerVolume = 55, DeviceId = 63;

        // Power 1: VREF through 80 kOhm (slow charge, no pop), analog bias, tie-off buffer
        private const int Power1Reference = 0x00D;
        // Power 1 running: also the microphone bias and both AUX mixers
        private const int Power1On = 0x0DD;
        // Power 2: headphone drivers, ADC boost stages, PGAs, ADCs
        private const int Power2On = 0x1BF;
        // Power 3: AUXOUT and speaker drivers, main mixers, DACs
        private const int Power3On = 0x1EF;

        // Output control: thermal shutdown on, outputs not boosted (speaker supply up to 3.6 V)
        private const int OutputControlValue = 0x002;

        private const int VolumeUpdate = 0x100, OutputMute = 0x040, SoftMute = 0x040;
        // DAC 128x oversampling (lower noise); ADC high-pass filter on and 128x oversampling
        private const int DacControlValue = 0x008, AdcControlValue = 0x108;

        // Headphone and speaker volume: 0 = -57 dB ... 63 = +6 dB, 1 dB steps
        private const double MinVolumeDb = -57.0, MaxVolumeDb = 6.0;
        // Microphone PGA: 0 = -12 dB ... 63 = +35.25 dB, 0.75 dB steps; the boost stage adds 20 dB
        private const double MinPgaDb = -12.0, MaxPgaDb = 35.25, BoostDb = 20.0;

        // Sample-rate field (R7 SMPLR): it sets the filters, not the rate
        private static readonly int[] FilterRates = { 48000, 32000, 24000, 16000, 12000, 8000 };
        // MCLK divider (R6 MCLKSEL): MCLK / divider = 256 x the sample rate
        private static readonly double[] MclkDividers = { 1, 1.5, 2, 3, 4, 6, 8, 12 };

        private readonly I2cDevice i2c;
        private readonly bool bridgedSpeaker;
        private readonly byte[] write2 = new byte[2];
        private readonly byte[] read2 = new byte[2];
        private readonly byte[] address1 = new byte[1];
        private int volume = 70;
        private bool mute;
        private bool configured;

        /// <summary>The codec is set up (Configure) and running (Enable(true)).</summary>
        public bool Enabled { get; private set; }

        /// <param name="i2cBus">I2C bus number (EPN256.I2c.I2c2 for EPN256's codec)</param>
        /// <param name="address">7-bit address (the NAU8822's is fixed at 0x1A)</param>
        /// <param name="bridgedSpeaker">
        /// The speaker is wired across LSPKOUT and RSPKOUT (bridge-tied load), as
        /// on EPN256: the right speaker output then plays inverted, so the speaker
        /// gets twice the swing. False for two speakers, each to ground.
        /// </param>
        public NAU8822Controller(int i2cBus, byte address = DefaultAddress, bool bridgedSpeaker = true) {
            this.i2c = I2cDevice.Create(new I2cConnectionSettings(i2cBus, address));
            this.bridgedSpeaker = bridgedSpeaker;
        }

        /// <summary>Device ID register (R63): 0x01A for a NAU8822</summary>
        public int ChipId => this.ReadRegister(DeviceId);

        /// <summary>
        /// Resets the codec and sets it up for I2S, as the board's slave (the
        /// board makes MCLK, bit clock and frame clock). The outputs stay off
        /// until <see cref="Enable"/>. Takes about 250 ms: the codec's reference
        /// voltage charges slowly so the outputs do not pop.
        /// </summary>
        /// <param name="sampleRate">frame clock in Hz, 8000 to 48000</param>
        /// <param name="mclkPerSample">MCLK / sample rate (256 on Endpoint's SAI)</param>
        /// <param name="bitsPerSample">16, 20, 24 or 32</param>
        public void Configure(int sampleRate, int mclkPerSample = 256, int bitsPerSample = 16) {
            if (sampleRate < 8000 || sampleRate > 48000) {
                throw new ArgumentOutOfRangeException(nameof(sampleRate), sampleRate, "8000 to 48000 Hz");
            }
            var mclkSelect = Array.IndexOf(MclkDividers, mclkPerSample / 256.0);
            if (mclkSelect < 0) {
                throw new ArgumentException($"The NAU8822 cannot run from MCLK = {mclkPerSample} x the sample rate: use 256, 384, 512, 768, 1024, 1536, 2048 or 3072", nameof(mclkPerSample));
            }
            var wordLength = bitsPerSample switch {
                16 => 0,
                20 => 1,
                24 => 2,
                32 => 3,
                _ => throw new ArgumentOutOfRangeException(nameof(bitsPerSample), bitsPerSample, "16, 20, 24 or 32"),
            };

            // The first transfer after power-up can fail while the bus settles
            this.WriteRegister(Reset, 0, retry: true);
            var id = this.ReadRegister(DeviceId);
            if (id != 0x01A) {
                throw new System.IO.IOException($"No NAU8822 on the bus: device ID 0x{id:X3}, not 0x01A");
            }
            this.Enabled = false;

            // Outputs muted and off while the codec starts (datasheet section 11.2)
            this.WriteRegister(OutputControl, OutputControlValue);
            this.WriteOutputVolume(LeftHeadphoneVolume, RightHeadphoneVolume, 0, true);
            this.WriteOutputVolume(LeftSpeakerVolume, RightSpeakerVolume, 0, true);
            this.WriteRegister(Power1, 0x004);             // tie-off buffer first
            this.WriteRegister(Power1, Power1Reference);   // then VREF, slowly
            Thread.Sleep(250);

            this.WriteRegister(AudioInterface, (wordLength << 5) | (0b10 << 3));  // I2S
            this.WriteRegister(Companding, 0);
            this.WriteRegister(Clock1, mclkSelect << 5);    // MCLK pin, no PLL, slave
            this.WriteRegister(Clock2, FilterRate(sampleRate) << 1);
            this.WriteRegister(DacControl, DacControlValue | (this.mute ? SoftMute : 0));
            this.WriteRegister(AdcControl, AdcControlValue);
            this.WriteRegister(RightSpeakerSubmix, this.bridgedSpeaker ? 0x010 : 0x000);
            this.configured = true;
        }

        /// <summary>
        /// Turns the codec's DAC, ADC, microphone input and outputs on (at
        /// <see cref="Volume"/>) or off (muted, low power).
        /// </summary>
        public void Enable(bool enable) {
            if (enable == this.Enabled) {
                return;
            }
            if (!this.configured) {
                throw new InvalidOperationException("Call Configure first");
            }
            if (enable) {
                this.WriteRegister(Power1, Power1On);
                this.WriteRegister(Power2, Power2On);
                this.WriteRegister(Power3, Power3On);
                this.Enabled = true;
                this.Volume = this.volume;
            }
            else {
                this.WriteOutputVolume(LeftHeadphoneVolume, RightHeadphoneVolume, 0, true);
                this.WriteOutputVolume(LeftSpeakerVolume, RightSpeakerVolume, 0, true);
                this.WriteRegister(Power3, 0);
                this.WriteRegister(Power2, 0);
                this.WriteRegister(Power1, Power1Reference);  // VREF stays up: no pop at the next Enable
                this.Enabled = false;
            }
        }

        /// <summary>
        /// Headphone and speaker volume, 0 to 100 (0 = off, 1..100 = -50..0 dB,
        /// the same curve as ES8311Controller). Kept while the codec is off.
        /// </summary>
        public int Volume {
            get => this.volume;
            set {
                if (value < 0 || value > 100) {
                    throw new ArgumentOutOfRangeException(nameof(value), value, "0 to 100");
                }
                this.volume = value;
                if (this.Enabled) {
                    if (value == 0) {
                        this.WriteOutputVolume(LeftHeadphoneVolume, RightHeadphoneVolume, 0, true);
                        this.WriteOutputVolume(LeftSpeakerVolume, RightSpeakerVolume, 0, true);
                    }
                    else {
                        this.SetVolumeDb(-50.0 + 50.0 * value / 100.0);
                    }
                }
            }
        }

        /// <summary>Headphone and speaker level in dB, -57 to +6 in 1 dB steps</summary>
        public void SetVolumeDb(double db) {
            var step = (int)Math.Round(Math.Clamp(db, MinVolumeDb, MaxVolumeDb) - MinVolumeDb);
            this.WriteOutputVolume(LeftHeadphoneVolume, RightHeadphoneVolume, step, false);
            this.WriteOutputVolume(LeftSpeakerVolume, RightSpeakerVolume, step, false);
        }

        /// <summary>Mutes the DAC, ramping down so there is no click (the codec keeps running)</summary>
        public bool Mute {
            get => this.mute;
            set {
                this.mute = value;
                if (this.configured) {
                    this.WriteRegister(DacControl, DacControlValue | (value ? SoftMute : 0));
                }
            }
        }

        /// <summary>
        /// The codec's microphone gain, -12 to +55.25 dB: the PGA (-12 to
        /// +35.25 dB in 0.75 dB steps), plus its 20 dB boost stage above that.
        /// The reset value is +20 dB.
        /// </summary>
        public void SetMicrophoneGainDb(double db) {
            db = Math.Clamp(db, MinPgaDb, MaxPgaDb + BoostDb);
            var boost = db > MaxPgaDb;
            if (boost) {
                db -= BoostDb;
            }
            var step = (int)Math.Round((db - MinPgaDb) / 0.75);
            this.WriteRegister(LeftAdcBoost, boost ? 0x100 : 0x000);
            this.WriteRegister(RightAdcBoost, boost ? 0x100 : 0x000);
            this.WriteRegister(LeftPgaGain, step);
            this.WriteRegister(RightPgaGain, VolumeUpdate | step);   // both sides change together
        }

        /// <summary>Reads a 9-bit register</summary>
        public int ReadRegister(byte register) {
            this.address1[0] = (byte)(register << 1);
            this.i2c.WriteRead(this.address1, this.read2);
            return ((this.read2[0] & 1) << 8) | this.read2[1];
        }

        /// <summary>Writes a 9-bit register</summary>
        public void WriteRegister(byte register, int value) => this.WriteRegister(register, value, retry: false);

        private void WriteRegister(byte register, int value, bool retry) {
            if (register > 0x7F || value < 0 || value > 0x1FF) {
                throw new ArgumentOutOfRangeException(nameof(value), "Registers 0 to 127, values 0 to 0x1FF");
            }
            this.write2[0] = (byte)((register << 1) | (value >> 8));
            this.write2[1] = (byte)value;
            try {
                this.i2c.Write(this.write2);
            }
            catch (System.IO.IOException) when (retry) {
                Thread.Sleep(1);
                this.i2c.Write(this.write2);
            }
        }

        // Left without the update bit, then right with it: both sides change together
        private void WriteOutputVolume(byte left, byte right, int step, bool muted) {
            var value = step | (muted ? OutputMute : 0);
            this.WriteRegister(left, value);
            this.WriteRegister(right, VolumeUpdate | value);
        }

        private static int FilterRate(int sampleRate) {
            var best = 0;
            for (var i = 1; i < FilterRates.Length; i++) {
                if (Math.Abs(FilterRates[i] - sampleRate) < Math.Abs(FilterRates[best] - sampleRate)) {
                    best = i;
                }
            }
            return best;
        }

        public void Dispose() {
            try {
                if (this.Enabled) {
                    this.Enable(false);
                }
            }
            catch (System.IO.IOException) {
                // the codec may be gone (unpowered); still free the bus
            }
            this.i2c.Dispose();
        }
    }
}
