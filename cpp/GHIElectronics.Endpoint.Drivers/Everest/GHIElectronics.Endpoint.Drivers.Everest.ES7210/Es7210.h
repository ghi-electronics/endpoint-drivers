// Everest Semiconductor ES7210 4-channel microphone ADC for GHI Endpoint (C/C++).
// The board receives audio over I2S/TDM (SAI); this driver sets the ADC up over
// I2C. The same API as .NET's GHIElectronics.Endpoint.Drivers.Everest.ES7210.
// Header-only; drop this file next to main.cpp.
//
// Ported from Espressif's esp_codec_dev (device/es7210/es7210.c),
// Copyright 2023 Espressif Systems (Shanghai) CO LTD, Apache-2.0
// (http://www.apache.org/licenses/LICENSE-2.0). Changed for Endpoint: the I2C
// calls and the API.
//
// With 3 or 4 microphones on, the ES7210 sends them in TDM slots 0 to 3 on one
// data line; with 1 or 2 it sends standard I2S (left/right).
//
//     #include <endpoint.h>
//     #include "Es7210.h"
//
//     using namespace GHIElectronics::Endpoint;
//     using namespace GHIElectronics::Endpoint::Drivers::Everest::ES7210;
//
//     Core::I2cController::Initialize(Core::EPM815::I2c::I2c4);
//     ES7210Controller adc(Core::EPM815::I2c::I2c4);
//     adc.Configure(48000);   // all 4 inputs, TDM, 16 bits
//     adc.SetGainDb(30);      // as the LAFVIN kit
//     adc.Enable(true);
#pragma once

#include <cstdint>

#include <endpoint.h>

namespace GHIElectronics::Endpoint::Drivers::Everest::ES7210 {

class ES7210Controller {
public:
    // 7-bit I2C address with AD1 = 0, AD0 = 1 (0x82 in 8-bit form, as the LAFVIN kit). Others: 0x40 to 0x43.
    static constexpr uint8_t DefaultAddress = 0x41;

    enum Microphones : int {
        Mic1 = 0x01,
        Mic2 = 0x02,
        Mic3 = 0x04,
        Mic4 = 0x08,
        All = Mic1 | Mic2 | Mic3 | Mic4,
    };

    // i2cBus: I2C bus number (for example EPM815::I2c::I2c4); address: 7-bit address, 0x40 to 0x43
    explicit ES7210Controller(int i2cBus, uint8_t address = DefaultAddress)
        : i2c_(Devices::I2c::I2cDevice::Create(Devices::I2c::I2cConnectionSettings(i2cBus, address))) {}

    ~ES7210Controller() { Dispose(); }
    ES7210Controller(const ES7210Controller&) = delete;
    ES7210Controller& operator=(const ES7210Controller&) = delete;

    // The ADC is set up (Configure) and running (Enable(true)).
    bool Enabled() const { return enabled_; }

    // Chip ID registers 0x3D and 0x3E: 0x7210 for an ES7210
    int ChipId() { return (ReadRegister(ChipId1) << 8) | ReadRegister(ChipId2); }

    // Sets the ADC up as the board's slave (the board makes MCLK, bit clock and
    // frame clock), I2S format. Call before Enable.
    // sampleRate: frame clock in Hz (any rate with MCLK = 256 x rate)
    // microphones: inputs to turn on; 3 or 4 inputs use TDM
    // bitsPerSample: bits per TDM slot or I2S channel: 16, 24 or 32
    void Configure(int sampleRate = 48000, int microphones = All, int bitsPerSample = 16) {
        if ((microphones & All) == 0) {
            throw Core::ArgumentException("Turn on at least one microphone");
        }
        microphones_ = microphones & All;

        // es7210_open (slave mode: the clock dividers follow MCLK, as on the kit)
        WriteRegister(Reset00, 0xFF);
        WriteRegister(Reset00, 0x41);
        WriteRegister(ClockOff01, 0x3F);
        WriteRegister(TimeControl0_09, 0x30);  // chip state cycle
        WriteRegister(TimeControl1_0A, 0x30);  // power-on state cycle
        WriteRegister(Adc12Hpf2_23, 0x2A);     // high-pass filters
        WriteRegister(Adc12Hpf1_22, 0x0A);
        WriteRegister(Adc34Hpf2_20, 0x0A);
        WriteRegister(Adc34Hpf1_21, 0x2A);
        UpdateRegister(ModeConfig08, 0x01, 0x00);  // slave
        WriteRegister(Analog40, 0x43);             // VDDA 3.3 V, VMID 5 kOhm start
        WriteRegister(Mic12Bias41, 0x70);          // microphone bias 2.87 V
        WriteRegister(Mic34Bias42, 0x70);
        WriteRegister(Osr07, 0x20);
        WriteRegister(MainClock02, 0xC1);          // DLL, doubler, divide by 1; clears the state
        SelectMicrophones();
        SetGainDb(30);
        clockOffRegister_ = ReadRegister(ClockOff01);

        // es7210_set_fs: bits, I2S format (the sample rate needs nothing in slave mode)
        uint8_t iface = ReadRegister(SdpInterface1_11) & 0x1F;
        switch (bitsPerSample) {
            case 16: iface |= 0x60; break;
            case 24: break;
            case 32: iface |= 0x80; break;
            default: throw Core::ArgumentOutOfRangeException("bitsPerSample: 16, 24 or 32");
        }
        iface &= 0xFC;  // I2S
        WriteRegister(SdpInterface1_11, iface);

        (void)sampleRate;  // kept for the API: slave mode needs no rate setting
        configured_ = true;
    }

    // Turns the microphones and ADC on or off (low power)
    void Enable(bool enable) {
        if (!configured_) {
            throw Core::InvalidOperationException("Call Configure first");
        }
        if (enable == enabled_) {
            return;
        }
        if (enable) {
            WriteRegister(ClockOff01, clockOffRegister_);
            WriteRegister(PowerDown06, 0x00);
            WriteRegister(Analog40, 0x43);
            WriteRegister(Mic1Power47, 0x08);
            WriteRegister(Mic2Power48, 0x08);
            WriteRegister(Mic3Power49, 0x08);
            WriteRegister(Mic4Power4A, 0x08);
            SelectMicrophones();
            WriteRegister(Analog40, 0x43);
            WriteRegister(Reset00, 0x71);
            WriteRegister(Reset00, 0x41);
        }
        else {
            WriteRegister(Mic1Power47, 0xFF);
            WriteRegister(Mic2Power48, 0xFF);
            WriteRegister(Mic3Power49, 0xFF);
            WriteRegister(Mic4Power4A, 0xFF);
            WriteRegister(Mic12Power4B, 0xFF);
            WriteRegister(Mic34Power4C, 0xFF);
            WriteRegister(Analog40, 0xC0);
            WriteRegister(ClockOff01, 0x7F);
            WriteRegister(PowerDown06, 0x07);
        }
        enabled_ = enable;
    }

    // Analog gain of the turned-on inputs, 0 to 37.5 dB (3 dB steps to 33 dB,
    // then 34.5, 36 and 37.5 dB); which: the inputs to change (default: all)
    void SetGainDb(double db, int which = All) {
        gain_ = GainCode(db);
        for (int i = 0; i < 4; i++) {
            int mic = 1 << i;
            if ((microphones_ & mic) != 0 && (which & mic) != 0) {
                UpdateRegister(static_cast<uint8_t>(Mic1Gain43 + i), 0x0F, gain_);
            }
        }
    }

    // Mutes or unmutes all four ADC channels
    void Mute(bool mute) {
        uint8_t v = mute ? 0x03 : 0x00;
        UpdateRegister(Adc34MuteRange14, 0x03, v);
        UpdateRegister(Adc12MuteRange15, 0x03, v);
    }

    uint8_t ReadRegister(uint8_t reg) {
        uint8_t address[1] = {reg};
        uint8_t value[1] = {0};
        i2c_.WriteRead(address, value);
        return value[0];
    }

    void WriteRegister(uint8_t reg, uint8_t value) {
        uint8_t data[2] = {reg, value};
        i2c_.Write(data);
    }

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
            // the ADC may be gone (unpowered)
        }
        i2c_.Dispose();
    }

private:
    // Registers
    static constexpr uint8_t Reset00 = 0x00, ClockOff01 = 0x01, MainClock02 = 0x02, PowerDown06 = 0x06, Osr07 = 0x07,
                             ModeConfig08 = 0x08, TimeControl0_09 = 0x09, TimeControl1_0A = 0x0A,
                             SdpInterface1_11 = 0x11, SdpInterface2_12 = 0x12, Adc34MuteRange14 = 0x14,
                             Adc12MuteRange15 = 0x15, Adc34Hpf2_20 = 0x20, Adc34Hpf1_21 = 0x21, Adc12Hpf1_22 = 0x22,
                             Adc12Hpf2_23 = 0x23, Analog40 = 0x40, Mic12Bias41 = 0x41, Mic34Bias42 = 0x42,
                             Mic1Gain43 = 0x43, Mic1Power47 = 0x47, Mic2Power48 = 0x48, Mic3Power49 = 0x49,
                             Mic4Power4A = 0x4A, Mic12Power4B = 0x4B, Mic34Power4C = 0x4C, ChipId1 = 0x3D, ChipId2 = 0x3E;

    void UpdateRegister(uint8_t reg, uint8_t mask, uint8_t value) {
        WriteRegister(reg, static_cast<uint8_t>((ReadRegister(reg) & ~mask) | (value & mask)));
    }

    // get_db of esp_codec_dev
    static uint8_t GainCode(double db) {
        db += 0.5;
        if (db < 33) {
            return static_cast<uint8_t>(db < 3 ? 0 : static_cast<int>(db / 3));
        }
        return db < 34.5 ? 10 : db < 36 ? 12 : db < 37 ? 13 : 14;
    }

    // es7210_mic_select
    void SelectMicrophones() {
        for (int i = 0; i < 4; i++) {
            UpdateRegister(static_cast<uint8_t>(Mic1Gain43 + i), 0x10, 0x00);
        }
        WriteRegister(Mic12Power4B, 0xFF);
        WriteRegister(Mic34Power4C, 0xFF);

        for (int i = 0; i < 4; i++) {
            if ((microphones_ & (1 << i)) == 0) {
                continue;
            }
            bool mic12 = i < 2;
            UpdateRegister(ClockOff01, mic12 ? 0x0B : 0x15, 0x00);
            WriteRegister(mic12 ? Mic12Power4B : Mic34Power4C, 0x00);
            UpdateRegister(static_cast<uint8_t>(Mic1Gain43 + i), 0x10, 0x10);
            UpdateRegister(static_cast<uint8_t>(Mic1Gain43 + i), 0x0F, gain_);
        }

        int count = 0;
        for (int m = microphones_; m != 0; m >>= 1) {
            count += m & 1;
        }
        WriteRegister(SdpInterface2_12, count >= 3 ? 0x02 : 0x00);  // TDM with 3 or 4 inputs
    }

    Devices::I2c::I2cDevice i2c_;
    int microphones_ = All;
    uint8_t gain_ = 10;  // 30 dB
    uint8_t clockOffRegister_ = 0;
    bool configured_ = false;
    bool enabled_ = false;
    bool disposed_ = false;
};

}  // namespace GHIElectronics::Endpoint::Drivers::Everest::ES7210