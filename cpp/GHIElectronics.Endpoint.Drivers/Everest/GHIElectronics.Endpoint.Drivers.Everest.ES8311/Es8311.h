// Everest Semiconductor ES8311 mono audio codec (DAC + ADC) for GHI Endpoint (C/C++).
// The board sends audio over I2S (SAI); this driver sets the codec up over I2C.
// The same API as .NET's GHIElectronics.Endpoint.Drivers.Everest.ES8311.
// Header-only; drop this file next to main.cpp.
//
// Ported from Espressif's esp_codec_dev (device/es8311/es8311.c),
// Copyright 2023 Espressif Systems (Shanghai) CO LTD, Apache-2.0
// (http://www.apache.org/licenses/LICENSE-2.0). Changed for Endpoint: the I2C
// and GPIO calls, the API, and the volume mapping of esp_codec_dev moved here.
//
//     #include <endpoint.h>
//     #include "Es8311.h"
//
//     using namespace GHIElectronics::Endpoint;
//     using namespace GHIElectronics::Endpoint::Drivers::Everest::ES8311;
//
//     Core::I2cController::Initialize(Core::EPM815::I2c::I2c4);
//     Devices::Gpio::GpioController gpio;
//     ES8311Controller codec(Core::EPM815::I2c::I2c4, ES8311Controller::DefaultAddress, &gpio,
//                            Core::EPM815::Gpio::Pin::PF14);
//     codec.Configure(48000);   // MCLK = 256 x 48 kHz from the board
//     codec.Enable(true);       // codec on, amplifier on, unmuted
//     codec.Volume(70);         // 0 to 100
#pragma once

#include <cmath>
#include <cstdint>
#include <string>

#include <endpoint.h>

namespace GHIElectronics::Endpoint::Drivers::Everest::ES8311 {

class ES8311Controller {
public:
    // 7-bit I2C address with CE low (0x30 in 8-bit form). CE high: 0x19.
    static constexpr uint8_t DefaultAddress = 0x18;

    // i2cBus: I2C bus number (for example EPM815::I2c::I2c4)
    // address: 7-bit address: 0x18 (CE low) or 0x19
    // gpio: for the amplifier enable pin; owned by the caller
    // paPin: amplifier enable pin (PA_EN), or -1 when there is none
    // paActiveHigh: the amplifier is on when the pin is high
    ES8311Controller(int i2cBus, uint8_t address = DefaultAddress, Devices::Gpio::GpioController* gpio = nullptr,
                     int paPin = -1, bool paActiveHigh = true)
        : i2c_(Devices::I2c::I2cDevice::Create(Devices::I2c::I2cConnectionSettings(i2cBus, address))),
          gpio_(gpio), paPin_(paPin), paActiveHigh_(paActiveHigh) {
        if (paPin >= 0) {
            if (gpio == nullptr) {
                throw Core::ArgumentException("A GpioController is needed for the amplifier pin");
            }
            gpio->OpenPin(paPin, Devices::Gpio::PinMode::Output);
            SetAmplifier(false);
        }
    }

    ~ES8311Controller() { Dispose(); }
    ES8311Controller(const ES8311Controller&) = delete;
    ES8311Controller& operator=(const ES8311Controller&) = delete;

    // The codec is set up (Configure) and running (Enable(true)).
    bool Enabled() const { return enabled_; }

    // Amplifier gain in dB, from the board's amplifier and DAC supply voltages
    // (20 log(dac / pa) + gain, as esp_codec_dev). The kit's 5 V amplifier and
    // 3.3 V codec give -3.6 dB. Used by Volume.
    double HardwareGainDb() const { return hardwareGainDb_; }
    void HardwareGainDb(double db) { hardwareGainDb_ = db; }

    // Chip ID registers 0xFD and 0xFE: 0x8311 for an ES8311
    int ChipId() { return (ReadRegister(ChipId1) << 8) | ReadRegister(ChipId2); }

    // Sets the codec up for I2S, as the board's slave (the board makes MCLK,
    // bit clock and frame clock). Call before Enable.
    // mclkPerSample: MCLK / sample rate (256 on Endpoint's SAI); bitsPerSample: 16, 24 or 32
    // useMclk: false: the codec makes its clock from the bit clock (no MCLK wire)
    // dacReference: put the DAC output on the ADC's right channel (echo-cancel reference)
    void Configure(int sampleRate, int mclkPerSample = 256, int bitsPerSample = 16, bool useMclk = true,
                   bool dacReference = true) {
        const uint32_t* coefficient = FindCoefficient(static_cast<uint32_t>(sampleRate * mclkPerSample),
                                                      static_cast<uint32_t>(sampleRate));
        if (coefficient == nullptr) {
            throw Core::ArgumentException("The ES8311 cannot run " + std::to_string(sampleRate) + " Hz with a " +
                                          std::to_string(sampleRate * mclkPerSample) + " Hz MCLK");
        }
        useMclk_ = useMclk;

        // es8311_open
        if (ReadRegister(System0D) != 0xFA) {
            WriteRegister(System0D, 0xFA);
        }
        // I2C noise immunity; written twice because the first write after power-up can fail
        Write(Gpio44, 0x08, true);
        WriteRegister(Gpio44, 0x08);

        WriteRegister(Clk01, 0x30);
        WriteRegister(Clk02, 0x00);
        WriteRegister(Clk03, 0x10);
        WriteRegister(Adc16, 0x24);
        WriteRegister(Clk04, 0x10);
        WriteRegister(Clk05, 0x00);
        WriteRegister(System0B, 0x00);
        WriteRegister(System0C, 0x00);
        WriteRegister(System10, 0x1F);
        WriteRegister(System11, 0x7F);
        WriteRegister(Reset00, 0x80);

        WriteRegister(Reset00, ReadRegister(Reset00) & 0xBF);                 // slave
        WriteRegister(Clk01, ClockManager01());                                // MCLK source, not inverted
        WriteRegister(Clk06, static_cast<uint8_t>(ReadRegister(Clk06) & ~0x20));  // SCLK not inverted

        WriteRegister(System13, 0x10);
        WriteRegister(Adc1B, 0x0A);
        WriteRegister(Adc1C, 0x6A);
        // 0x58: ADC left = microphone, ADC right = DAC output (reference)
        WriteRegister(Gpio44, dacReference ? 0x58 : 0x08);

        // es8311_set_fs: bits, I2S format, clocks
        uint8_t dacInterface = ReadRegister(SdpIn09);
        uint8_t adcInterface = ReadRegister(SdpOut0A);
        switch (bitsPerSample) {
            case 16:
                dacInterface |= 0x0C;
                adcInterface |= 0x0C;
                break;
            case 24:
                dacInterface &= static_cast<uint8_t>(~0x1C);
                adcInterface &= static_cast<uint8_t>(~0x1C);
                break;
            case 32:
                dacInterface |= 0x10;
                adcInterface |= 0x10;
                break;
            default:
                throw Core::ArgumentOutOfRangeException("bitsPerSample: 16, 24 or 32");
        }
        dacInterface &= 0xFC;  // I2S
        adcInterface &= 0xFC;
        WriteRegister(SdpIn09, dacInterface);
        WriteRegister(SdpOut0A, adcInterface);

        ConfigureClocks(coefficient, sampleRate);
    }

    // Turns the DAC and ADC on (unmuted, amplifier on) or off (low power)
    void Enable(bool enable) {
        if (enable == enabled_) {
            return;
        }
        if (enable) {
            Start();
            SetAmplifier(true);
            Mute(false);
            Volume(volume_);
        }
        else {
            Mute(true);
            SetAmplifier(false);
            Suspend();
        }
        enabled_ = enable;
    }

    // Output volume 0 to 100 (esp_codec_dev's curve: 0 = off, 1..100 = -50..0 dB)
    int Volume() const { return volume_; }
    void Volume(int value) {
        if (value < 0 || value > 100) {
            throw Core::ArgumentOutOfRangeException("Volume: 0 to 100");
        }
        volume_ = value;
        SetVolumeDb(value == 0 ? -96.0 : -50.0 + 50.0 * value / 100.0);
    }

    // Output level in dB at the speaker (the amplifier's gain is taken off)
    void SetVolumeDb(double db) {
        db -= hardwareGainDb_;
        int reg;
        if (db >= MaxVolumeDb) {
            reg = 0xFF;
        }
        else if (db <= MinVolumeDb) {
            reg = 0x00;
        }
        else {
            reg = static_cast<int>((db - MinVolumeDb) * 255.0 / (MaxVolumeDb - MinVolumeDb));
        }
        WriteRegister(Dac32, static_cast<uint8_t>(reg));
    }

    // Mutes the DAC (the codec keeps running)
    void Mute(bool mute) {
        uint8_t v = ReadRegister(Dac31) & 0x9F;
        WriteRegister(Dac31, mute ? (v | 0x60) : v);
    }

    // The codec's own microphone input gain, 0 to 42 dB in 6 dB steps
    void SetMicrophoneGainDb(double db) {
        int step = db < 6 ? 0 : db >= 42 ? 7 : static_cast<int>(db / 6);
        WriteRegister(Adc16, static_cast<uint8_t>(step));
    }

    uint8_t ReadRegister(uint8_t reg) {
        uint8_t address[1] = {reg};
        uint8_t value[1] = {0};
        i2c_.WriteRead(address, value);
        return value[0];
    }

    void WriteRegister(uint8_t reg, uint8_t value) { Write(reg, value, false); }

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
            // the codec may be gone (unpowered); still free the pins
        }
        if (paPin_ >= 0 && gpio_ != nullptr && gpio_->IsPinOpen(paPin_)) {
            gpio_->ClosePin(paPin_);
        }
        i2c_.Dispose();
    }

private:
    // Registers
    static constexpr uint8_t Reset00 = 0x00, Clk01 = 0x01, Clk02 = 0x02, Clk03 = 0x03, Clk04 = 0x04, Clk05 = 0x05,
                             Clk06 = 0x06, Clk07 = 0x07, Clk08 = 0x08, SdpIn09 = 0x09, SdpOut0A = 0x0A, System0B = 0x0B,
                             System0C = 0x0C, System0D = 0x0D, System0E = 0x0E, System10 = 0x10, System11 = 0x11,
                             System12 = 0x12, System13 = 0x13, System14 = 0x14, Adc15 = 0x15, Adc16 = 0x16, Adc17 = 0x17,
                             Adc1B = 0x1B, Adc1C = 0x1C, Dac31 = 0x31, Dac32 = 0x32, Dac37 = 0x37, Gpio44 = 0x44,
                             Gp45 = 0x45, ChipId1 = 0xFD, ChipId2 = 0xFE;

    // DAC volume register: 0x00 = -95.5 dB ... 0xFF = +32 dB
    static constexpr double MinVolumeDb = -95.5, MaxVolumeDb = 32.0;

    // Clock coefficients: mclk, rate, pre_div, pre_multi, adc_div, dac_div, fs_mode, lrck_h, lrck_l, bclk_div, adc_osr, dac_osr
    static const uint32_t* FindCoefficient(uint32_t mclk, uint32_t rate) {
        static constexpr uint32_t Coefficients[][12] = {
        // 8k
        {12288000, 8000, 0x06, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {18432000, 8000, 0x03, 0x02, 0x03, 0x03, 0x00, 0x05, 0xff, 0x18, 0x10, 0x20},
        {16384000, 8000, 0x08, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {8192000, 8000, 0x04, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {6144000, 8000, 0x03, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {4096000, 8000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {3072000, 8000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {2048000, 8000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {1536000, 8000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {1024000, 8000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        // 11.025k
        {11289600, 11025, 0x04, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {5644800, 11025, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {2822400, 11025, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {1411200, 11025, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        // 12k
        {12288000, 12000, 0x04, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {6144000, 12000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {3072000, 12000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {1536000, 12000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        // 16k
        {12288000, 16000, 0x03, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {18432000, 16000, 0x03, 0x02, 0x03, 0x03, 0x00, 0x02, 0xff, 0x0c, 0x10, 0x20},
        {16384000, 16000, 0x04, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {8192000, 16000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {6144000, 16000, 0x03, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {4096000, 16000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {3072000, 16000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {2048000, 16000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {1536000, 16000, 0x03, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        {1024000, 16000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20},
        // 22.05k
        {11289600, 22050, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {5644800, 22050, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {2822400, 22050, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {1411200, 22050, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        // 24k
        {12288000, 24000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {18432000, 24000, 0x03, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {6144000, 24000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {3072000, 24000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {1536000, 24000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        // 32k
        {12288000, 32000, 0x03, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {18432000, 32000, 0x03, 0x04, 0x03, 0x03, 0x00, 0x02, 0xff, 0x0c, 0x10, 0x10},
        {16384000, 32000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {8192000, 32000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {6144000, 32000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {4096000, 32000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {3072000, 32000, 0x03, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {2048000, 32000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {1536000, 32000, 0x03, 0x08, 0x01, 0x01, 0x01, 0x00, 0x7f, 0x02, 0x10, 0x10},
        {1024000, 32000, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        // 44.1k
        {11289600, 44100, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {5644800, 44100, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {2822400, 44100, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {1411200, 44100, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        // 48k
        {12288000, 48000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {18432000, 48000, 0x03, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {6144000, 48000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {3072000, 48000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {1536000, 48000, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        // 64k
        {12288000, 64000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {18432000, 64000, 0x03, 0x04, 0x03, 0x03, 0x01, 0x01, 0x7f, 0x06, 0x10, 0x10},
        {16384000, 64000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {8192000, 64000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {6144000, 64000, 0x01, 0x04, 0x03, 0x03, 0x01, 0x01, 0x7f, 0x06, 0x10, 0x10},
        {4096000, 64000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {3072000, 64000, 0x01, 0x08, 0x03, 0x03, 0x01, 0x01, 0x7f, 0x06, 0x10, 0x10},
        {2048000, 64000, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {1536000, 64000, 0x01, 0x08, 0x01, 0x01, 0x01, 0x00, 0xbf, 0x03, 0x18, 0x18},
        {1024000, 64000, 0x01, 0x08, 0x01, 0x01, 0x01, 0x00, 0x7f, 0x02, 0x10, 0x10},
        // 88.2k
        {11289600, 88200, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {5644800, 88200, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {2822400, 88200, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {1411200, 88200, 0x01, 0x08, 0x01, 0x01, 0x01, 0x00, 0x7f, 0x02, 0x10, 0x10},
        // 96k
        {24576000, 96000, 0x02, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {12288000, 96000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {18432000, 96000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {6144000, 96000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {3072000, 96000, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10},
        {1536000, 96000, 0x01, 0x08, 0x01, 0x01, 0x01, 0x00, 0x7f, 0x02, 0x10, 0x10},
        };
        for (const auto& c : Coefficients) {
            if (c[0] == mclk && c[1] == rate) {
                return c;
            }
        }
        return nullptr;
    }

    void Write(uint8_t reg, uint8_t value, bool retry) {
        uint8_t data[2] = {reg, value};
        try {
            i2c_.Write(data);
        }
        catch (const Core::IOException&) {
            if (!retry) {
                throw;
            }
            i2c_.Write(data);
        }
    }

    uint8_t ClockManager01() const {
        int v = 0x3F;
        if (!useMclk_) {
            v |= 0x80;  // internal MCLK from SCLK
        }
        return static_cast<uint8_t>(v);
    }

    void ConfigureClocks(const uint32_t* c, int sampleRate) {
        uint32_t preDiv = c[2], preMulti = c[3], adcDiv = c[4], dacDiv = c[5], fsMode = c[6], lrckH = c[7], lrckL = c[8],
                 bclkDiv = c[9], adcOsr = c[10], dacOsr = c[11];

        int v = ReadRegister(Clk02) & 0x07;
        v |= static_cast<int>(preDiv - 1) << 5;
        int multiplier = preMulti == 2 ? 1 : preMulti == 4 ? 2 : preMulti == 8 ? 3 : 0;
        if (!useMclk_) {
            multiplier = sampleRate == 8000 ? 2 : 3;
        }
        v |= multiplier << 3;
        WriteRegister(Clk02, static_cast<uint8_t>(v));

        WriteRegister(Clk05, static_cast<uint8_t>(((adcDiv - 1) << 4) | (dacDiv - 1)));

        v = ReadRegister(Clk03) & 0x80;
        v |= static_cast<int>(fsMode << 6) | static_cast<int>(adcOsr);
        WriteRegister(Clk03, static_cast<uint8_t>(v));

        v = ReadRegister(Clk04) & 0x80;
        v |= static_cast<int>(dacOsr);
        WriteRegister(Clk04, static_cast<uint8_t>(v));

        v = ReadRegister(Clk07) & 0xC0;
        v |= static_cast<int>(lrckH);
        WriteRegister(Clk07, static_cast<uint8_t>(v));

        WriteRegister(Clk08, static_cast<uint8_t>(lrckL));

        v = ReadRegister(Clk06) & 0xE0;
        v |= static_cast<int>(bclkDiv < 19 ? bclkDiv - 1 : bclkDiv);
        WriteRegister(Clk06, static_cast<uint8_t>(v));
    }

    // es8311_start in DAC mode, as the kit: the ADC's serial output stays off, so
    // it cannot fight the ES7210 if both data outputs share one wire
    void Start() {
        WriteRegister(Reset00, 0x80);  // slave
        WriteRegister(Clk01, ClockManager01());

        WriteRegister(SdpIn09, ReadRegister(SdpIn09) & 0xBF);

        WriteRegister(Adc17, 0xBF);
        WriteRegister(System0E, 0x02);
        WriteRegister(System12, 0x00);
        WriteRegister(System14, 0x1A);
        WriteRegister(System14, static_cast<uint8_t>(ReadRegister(System14) & ~0x40));  // analog microphone
        WriteRegister(System0D, 0x01);
        WriteRegister(Adc15, 0x40);
        WriteRegister(Dac37, 0x08);
        WriteRegister(Gp45, 0x00);
    }

    void Suspend() {
        static constexpr uint8_t steps[][2] = {
            {Dac32, 0x00},  {Adc17, 0x00},   {System0E, 0xFF}, {System12, 0x02}, {System14, 0x00},
            {System0D, 0xFA}, {Adc15, 0x00}, {Clk02, 0x10},    {Reset00, 0x00},  {Reset00, 0x1F},
            {Clk01, 0x30},  {Clk01, 0x00},   {Gp45, 0x00},     {System0D, 0xFC}, {Clk02, 0x00},
        };
        for (const auto& s : steps) {
            WriteRegister(s[0], s[1]);
        }
    }

    void SetAmplifier(bool on) {
        if (paPin_ >= 0) {
            gpio_->Write(paPin_, on == paActiveHigh_ ? Devices::Gpio::PinValue::High : Devices::Gpio::PinValue::Low);
        }
    }

    Devices::I2c::I2cDevice i2c_;
    Devices::Gpio::GpioController* gpio_;
    int paPin_;
    bool paActiveHigh_;
    bool useMclk_ = true;
    int volume_ = 70;
    bool enabled_ = false;
    bool disposed_ = false;
    double hardwareGainDb_ = 20 * std::log10(3.3 / 5.0);
};

}  // namespace GHIElectronics::Endpoint::Drivers::Everest::ES8311