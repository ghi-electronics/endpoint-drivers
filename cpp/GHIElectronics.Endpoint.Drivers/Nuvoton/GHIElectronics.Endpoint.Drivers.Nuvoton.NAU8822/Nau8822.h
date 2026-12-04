// Nuvoton NAU8822 stereo audio codec (DAC + ADC, headphone and speaker
// drivers, microphone preamplifier) for GHI Endpoint (C/C++). EPN256 has one
// on board, on I2C2 at 0x1A, wired to its I2S0. The board sends audio over I2S
// (SAI); this driver sets the codec up over I2C. Written from Nuvoton's
// NAU8822 datasheet (Rev 3.3). The same API as .NET's
// GHIElectronics.Endpoint.Drivers.Nuvoton.NAU8822.
// Header-only; drop this file next to main.cpp.
//
//     #include <endpoint.h>
//     #include "Nau8822.h"
//
//     using namespace GHIElectronics::Endpoint;
//     using namespace GHIElectronics::Endpoint::Drivers::Nuvoton::NAU8822;
//
//     Core::I2cController::Initialize(Core::EPN256::I2c::I2c2);
//     NAU8822Controller codec(Core::EPN256::I2c::I2c2);
//     codec.Configure(48000);   // MCLK = 256 x 48 kHz from the board
//     codec.Enable(true);       // codec on, unmuted
//     codec.Volume(70);         // 0 to 100
//     codec.SetMicrophoneGainDb(30);
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include <endpoint.h>

namespace GHIElectronics::Endpoint::Drivers::Nuvoton::NAU8822 {

class NAU8822Controller {
public:
    // The NAU8822's 7-bit I2C address, fixed by the chip (0x34 in 8-bit form)
    static constexpr uint8_t DefaultAddress = 0x1A;

    // i2cBus: I2C bus number (EPN256::I2c::I2c2 for EPN256's codec)
    // address: 7-bit address (the NAU8822's is fixed at 0x1A)
    // bridgedSpeaker: the speaker is wired across LSPKOUT and RSPKOUT
    //     (bridge-tied load), as on EPN256: the right speaker output then plays
    //     inverted, so the speaker gets twice the swing. False for two speakers,
    //     each to ground.
    explicit NAU8822Controller(int i2cBus, uint8_t address = DefaultAddress, bool bridgedSpeaker = true)
        : i2c_(Devices::I2c::I2cDevice::Create(Devices::I2c::I2cConnectionSettings(i2cBus, address))),
          bridgedSpeaker_(bridgedSpeaker) {}

    ~NAU8822Controller() { Dispose(); }
    NAU8822Controller(const NAU8822Controller&) = delete;
    NAU8822Controller& operator=(const NAU8822Controller&) = delete;

    // The codec is set up (Configure) and running (Enable(true)).
    bool Enabled() const { return enabled_; }

    // Device ID register (R63): 0x01A for a NAU8822
    int ChipId() { return ReadRegister(DeviceId); }

    // Resets the codec and sets it up for I2S, as the board's slave (the board
    // makes MCLK, bit clock and frame clock). The outputs stay off until Enable.
    // Takes about 250 ms: the codec's reference voltage charges slowly so the
    // outputs do not pop.
    // sampleRate: frame clock in Hz, 8000 to 48000
    // mclkPerSample: MCLK / sample rate (256 on Endpoint's SAI)
    // bitsPerSample: 16, 20, 24 or 32
    void Configure(int sampleRate, int mclkPerSample = 256, int bitsPerSample = 16) {
        if (sampleRate < 8000 || sampleRate > 48000) {
            throw Core::ArgumentOutOfRangeException("sampleRate: 8000 to 48000 Hz");
        }
        int mclkSelect = -1;
        for (int i = 0; i < 8; i++) {
            if (MclkDividers[i] * 256.0 == mclkPerSample) {
                mclkSelect = i;
            }
        }
        if (mclkSelect < 0) {
            throw Core::ArgumentException("The NAU8822 cannot run from MCLK = " + std::to_string(mclkPerSample) +
                                          " x the sample rate: use 256, 384, 512, 768, 1024, 1536, 2048 or 3072");
        }
        int wordLength;
        switch (bitsPerSample) {
            case 16: wordLength = 0; break;
            case 20: wordLength = 1; break;
            case 24: wordLength = 2; break;
            case 32: wordLength = 3; break;
            default: throw Core::ArgumentOutOfRangeException("bitsPerSample: 16, 20, 24 or 32");
        }

        // The first transfer after power-up can fail while the bus settles
        Write(Reset, 0, true);
        int id = ReadRegister(DeviceId);
        if (id != 0x01A) {
            char text[80];
            std::snprintf(text, sizeof text, "No NAU8822 on the bus: device ID 0x%03X, not 0x01A", id);
            throw Core::IOException(text);
        }
        enabled_ = false;

        // Outputs muted and off while the codec starts (datasheet section 11.2)
        WriteRegister(OutputControl, OutputControlValue);
        WriteOutputVolume(LeftHeadphoneVolume, RightHeadphoneVolume, 0, true);
        WriteOutputVolume(LeftSpeakerVolume, RightSpeakerVolume, 0, true);
        WriteRegister(Power1, 0x004);            // tie-off buffer first
        WriteRegister(Power1, Power1Reference);  // then VREF, slowly
        std::this_thread::sleep_for(std::chrono::milliseconds(250));

        WriteRegister(AudioInterface, (wordLength << 5) | (0b10 << 3));  // I2S
        WriteRegister(Companding, 0);
        WriteRegister(Clock1, mclkSelect << 5);   // MCLK pin, no PLL, slave
        WriteRegister(Clock2, FilterRate(sampleRate) << 1);
        WriteRegister(DacControl, DacControlValue | (mute_ ? SoftMute : 0));
        WriteRegister(AdcControl, AdcControlValue);
        WriteRegister(RightSpeakerSubmix, bridgedSpeaker_ ? 0x010 : 0x000);
        configured_ = true;
    }

    // Turns the codec's DAC, ADC, microphone input and outputs on (at Volume)
    // or off (muted, low power).
    void Enable(bool enable) {
        if (enable == enabled_) {
            return;
        }
        if (!configured_) {
            throw Core::InvalidOperationException("Call Configure first");
        }
        if (enable) {
            WriteRegister(Power1, Power1On);
            WriteRegister(Power2, Power2On);
            WriteRegister(Power3, Power3On);
            enabled_ = true;
            Volume(volume_);
        }
        else {
            WriteOutputVolume(LeftHeadphoneVolume, RightHeadphoneVolume, 0, true);
            WriteOutputVolume(LeftSpeakerVolume, RightSpeakerVolume, 0, true);
            WriteRegister(Power3, 0);
            WriteRegister(Power2, 0);
            WriteRegister(Power1, Power1Reference);  // VREF stays up: no pop at the next Enable
            enabled_ = false;
        }
    }

    // Headphone and speaker volume, 0 to 100 (0 = off, 1..100 = -50..0 dB, the
    // same curve as ES8311Controller). Kept while the codec is off.
    int Volume() const { return volume_; }
    void Volume(int value) {
        if (value < 0 || value > 100) {
            throw Core::ArgumentOutOfRangeException("Volume: 0 to 100");
        }
        volume_ = value;
        if (enabled_) {
            if (value == 0) {
                WriteOutputVolume(LeftHeadphoneVolume, RightHeadphoneVolume, 0, true);
                WriteOutputVolume(LeftSpeakerVolume, RightSpeakerVolume, 0, true);
            }
            else {
                SetVolumeDb(-50.0 + 50.0 * value / 100.0);
            }
        }
    }

    // Headphone and speaker level in dB, -57 to +6 in 1 dB steps
    void SetVolumeDb(double db) {
        int step = static_cast<int>(std::lround(std::clamp(db, MinVolumeDb, MaxVolumeDb) - MinVolumeDb));
        WriteOutputVolume(LeftHeadphoneVolume, RightHeadphoneVolume, step, false);
        WriteOutputVolume(LeftSpeakerVolume, RightSpeakerVolume, step, false);
    }

    // Mutes the DAC, ramping down so there is no click (the codec keeps running)
    bool Mute() const { return mute_; }
    void Mute(bool mute) {
        mute_ = mute;
        if (configured_) {
            WriteRegister(DacControl, DacControlValue | (mute ? SoftMute : 0));
        }
    }

    // The codec's microphone gain, -12 to +55.25 dB: the PGA (-12 to +35.25 dB
    // in 0.75 dB steps), plus its 20 dB boost stage above that. The reset
    // value is +20 dB.
    void SetMicrophoneGainDb(double db) {
        db = std::clamp(db, MinPgaDb, MaxPgaDb + BoostDb);
        bool boost = db > MaxPgaDb;
        if (boost) {
            db -= BoostDb;
        }
        int step = static_cast<int>(std::lround((db - MinPgaDb) / 0.75));
        WriteRegister(LeftAdcBoost, boost ? 0x100 : 0x000);
        WriteRegister(RightAdcBoost, boost ? 0x100 : 0x000);
        WriteRegister(LeftPgaGain, step);
        WriteRegister(RightPgaGain, VolumeUpdate | step);  // both sides change together
    }

    // Reads a 9-bit register
    int ReadRegister(uint8_t reg) {
        uint8_t address[1] = {static_cast<uint8_t>(reg << 1)};
        uint8_t value[2] = {0, 0};
        i2c_.WriteRead(address, value);
        return ((value[0] & 1) << 8) | value[1];
    }

    // Writes a 9-bit register
    void WriteRegister(uint8_t reg, int value) { Write(reg, value, false); }

    void Dispose() {
        if (disposed_) {
            return;
        }
        disposed_ = true;
        try {
            if (enabled_) {
                Enable(false);
            }
        }
        catch (const std::exception&) {
            // the codec may be gone (unpowered); still free the bus
        }
        i2c_.Dispose();
    }

private:
    // Registers (9-bit values)
    static constexpr uint8_t Reset = 0, Power1 = 1, Power2 = 2, Power3 = 3, AudioInterface = 4, Companding = 5,
                             Clock1 = 6, Clock2 = 7, DacControl = 10, AdcControl = 14, RightSpeakerSubmix = 43,
                             LeftPgaGain = 45, RightPgaGain = 46, LeftAdcBoost = 47, RightAdcBoost = 48,
                             OutputControl = 49, LeftHeadphoneVolume = 52, RightHeadphoneVolume = 53,
                             LeftSpeakerVolume = 54, RightSpeakerVolume = 55, DeviceId = 63;

    // Power 1: VREF through 80 kOhm (slow charge, no pop), analog bias, tie-off buffer
    static constexpr int Power1Reference = 0x00D;
    // Power 1 running: also the microphone bias and both AUX mixers
    static constexpr int Power1On = 0x0DD;
    // Power 2: headphone drivers, ADC boost stages, PGAs, ADCs
    static constexpr int Power2On = 0x1BF;
    // Power 3: AUXOUT and speaker drivers, main mixers, DACs
    static constexpr int Power3On = 0x1EF;

    // Output control: thermal shutdown on, outputs not boosted (speaker supply up to 3.6 V)
    static constexpr int OutputControlValue = 0x002;

    static constexpr int VolumeUpdate = 0x100, OutputMute = 0x040, SoftMute = 0x040;
    // DAC 128x oversampling (lower noise); ADC high-pass filter on and 128x oversampling
    static constexpr int DacControlValue = 0x008, AdcControlValue = 0x108;

    // Headphone and speaker volume: 0 = -57 dB ... 63 = +6 dB, 1 dB steps
    static constexpr double MinVolumeDb = -57.0, MaxVolumeDb = 6.0;
    // Microphone PGA: 0 = -12 dB ... 63 = +35.25 dB, 0.75 dB steps; the boost stage adds 20 dB
    static constexpr double MinPgaDb = -12.0, MaxPgaDb = 35.25, BoostDb = 20.0;

    // Sample-rate field (R7 SMPLR): it sets the filters, not the rate
    static constexpr int FilterRates[6] = {48000, 32000, 24000, 16000, 12000, 8000};
    // MCLK divider (R6 MCLKSEL): MCLK / divider = 256 x the sample rate
    static constexpr double MclkDividers[8] = {1, 1.5, 2, 3, 4, 6, 8, 12};

    static int FilterRate(int sampleRate) {
        int best = 0;
        for (int i = 1; i < 6; i++) {
            if (std::abs(FilterRates[i] - sampleRate) < std::abs(FilterRates[best] - sampleRate)) {
                best = i;
            }
        }
        return best;
    }

    void Write(uint8_t reg, int value, bool retry) {
        if (reg > 0x7F || value < 0 || value > 0x1FF) {
            throw Core::ArgumentOutOfRangeException("Registers 0 to 127, values 0 to 0x1FF");
        }
        uint8_t data[2] = {static_cast<uint8_t>((reg << 1) | (value >> 8)), static_cast<uint8_t>(value & 0xFF)};
        try {
            i2c_.Write(data);
        }
        catch (const Core::IOException&) {
            if (!retry) {
                throw;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            i2c_.Write(data);
        }
    }

    // Left without the update bit, then right with it: both sides change together
    void WriteOutputVolume(uint8_t left, uint8_t right, int step, bool muted) {
        int value = step | (muted ? OutputMute : 0);
        WriteRegister(left, value);
        WriteRegister(right, VolumeUpdate | value);
    }

    Devices::I2c::I2cDevice i2c_;
    bool bridgedSpeaker_;
    int volume_ = 70;
    bool mute_ = false;
    bool configured_ = false;
    bool enabled_ = false;
    bool disposed_ = false;
};

}  // namespace GHIElectronics::Endpoint::Drivers::Nuvoton::NAU8822
