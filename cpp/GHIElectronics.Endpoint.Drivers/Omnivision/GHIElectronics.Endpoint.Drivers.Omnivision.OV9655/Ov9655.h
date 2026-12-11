// OmniVision OV9655 camera (1.3 MP, parallel output) for GHI Endpoint's DCMI (C/C++).
// The board takes the pictures with DcmiController; this driver sets the camera
// up over I2C (SCCB), as TinyCLR OS's Ov9655 driver, and tells the DCMI how the
// camera's wires behave and what it sends. The same API as .NET's
// GHIElectronics.Endpoint.Drivers.Omnivision.OV9655. Header-only; drop this file
// next to main.cpp.
//
//     #include <endpoint.h>
//     #include "Ov9655.h"
//
//     using namespace GHIElectronics::Endpoint;
//     using namespace GHIElectronics::Endpoint::Devices::Camera;
//     using namespace GHIElectronics::Endpoint::Drivers::Omnivision::OV9655;
//
//     Core::I2cController::Initialize(Core::EPM815::I2c::I2c6);
//     Devices::Gpio::GpioController gpio;
//     DcmiController dcmi(Core::EPM815::Dcmi::Dcmi1);
//     OV9655Controller camera(dcmi, Core::EPM815::I2c::I2c6, &gpio, Core::EPM815::Gpio::Pin::PA5,
//                             Core::EPM815::Gpio::Pin::PC13);
//     camera.SetResolution(OV9655Controller::Resolution::Vga);   // RGB565, 640 x 480
//     std::vector<uint8_t> picture(dcmi.FrameSize());
//     dcmi.Capture(picture, 1000);
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <string>
#include <thread>

#include <endpoint.h>

namespace GHIElectronics::Endpoint::Drivers::Omnivision::OV9655 {

class OV9655Controller {
public:
    // 7-bit I2C address of the OV9655 (0x60 in 8-bit form)
    static constexpr uint8_t DefaultAddress = 0x30;

    // The picture sizes
    enum class Resolution {
        Vga = 0,  // 640 x 480, RGB565
    };

    // Powers the camera up and checks that it answers. The I2C bus must be
    // initialized (I2cController::Initialize).
    // dcmi: the DCMI the camera is connected to. i2cBus: its I2C bus (for example
    // EPM815::I2c::I2c6). gpio: for the reset and power-down pins, if the camera
    // has them. resetPin: low = reset, or -1. powerDownPin: high = off, or -1.
    // clock: the camera's clock in Hz, 10 to 48 MHz (16 MHz as TinyCLR).
    // clockFromBoard: true, the board gives the camera its clock; false, the
    // camera has its own oscillator of clock Hz, and the board's clock pin stays free.
    OV9655Controller(Devices::Camera::DcmiController& dcmi, int i2cBus, Devices::Gpio::GpioController* gpio = nullptr,
                     int resetPin = -1, int powerDownPin = -1, int clock = 16'000'000, bool clockFromBoard = true,
                     uint8_t address = DefaultAddress)
        : dcmi_(dcmi), gpio_(gpio), resetPin_(resetPin), powerDownPin_(powerDownPin), clock_(clock),
          i2c_(Devices::I2c::I2cDevice::Create(Devices::I2c::I2cConnectionSettings(i2cBus, address))) {
        if (clock < 10'000'000 || clock > 48'000'000) {
            throw Core::ArgumentOutOfRangeException("The OV9655 takes a 10 to 48 MHz clock");
        }
        if ((resetPin >= 0 || powerDownPin >= 0) && gpio == nullptr) {
            throw Core::ArgumentException("A GpioController is needed for the reset and power-down pins");
        }

        // How the OV9655's wires behave: HSYNC low between lines, VSYNC high
        // between frames, data on the rising edge of PIXCLK, 8 bits
        Devices::Camera::DcmiSettings settings;
        settings.HorizontalSyncPolarity = false;
        settings.VerticalSyncPolarity = true;
        settings.PixelClockPolarity = true;
        settings.SynchronizationMode = Devices::Camera::SynchronizationMode::Hardware;
        settings.ExtendedDataMode = Devices::Camera::ExtendedDataMode::Extended8bit;
        settings.SourceClock = clockFromBoard ? clock : 0;
        dcmi.SetActiveSettings(settings);

        // The clock first: the camera does not answer without it
        dcmi.Enable();
        try {
            if (powerDownPin >= 0) {
                gpio->OpenPin(powerDownPin, Devices::Gpio::PinMode::Output);
                gpio->Write(powerDownPin, Devices::Gpio::PinValue::Low);
            }
            if (resetPin >= 0) {
                gpio->OpenPin(resetPin, Devices::Gpio::PinMode::Output);
                gpio->Write(resetPin, Devices::Gpio::PinValue::Low);
                Sleep(20);
                gpio->Write(resetPin, Devices::Gpio::PinValue::High);
            }
            Sleep(20);

            int id = 0;
            try {
                id = ChipId();
            }
            catch (const std::exception&) {
                id = 0;
            }
            if (id >> 8 != 0x96) {
                char text[16];
                std::snprintf(text, sizeof text, "0x%02X", address);
                throw Core::InvalidOperationException(std::string("No OV9655 answers at address ") + text +
                                                      " on this I2C bus: check the wiring, the clock and the pins");
            }
            WriteRegister(Com7, 0x80);  // reset all registers
            Sleep(100);
            SetResolution(Resolution::Vga);
        }
        catch (...) {
            Dispose();
            throw;
        }
    }

    // Puts the camera in power-down, stops the board's camera clock, and frees the pins
    ~OV9655Controller() { Dispose(); }
    OV9655Controller(const OV9655Controller&) = delete;
    OV9655Controller& operator=(const OV9655Controller&) = delete;

    // Product and version (registers 0x0A and 0x0B): 0x9656 or 0x9657 for an OV9655
    int ChipId() { return (ReadRegister(Pid) << 8) | ReadRegister(Ver); }

    // Sets the camera's picture size, and the DCMI to the same. Not while the DCMI streams.
    void SetResolution(Resolution resolution) {
        switch (resolution) {
        case Resolution::Vga:
            for (size_t i = 0; i < sizeof Vga; i += 2) {
                WriteRegister(Vga[i], Vga[i + 1]);
                Sleep(2);
            }
            dcmi_.SetFormat(640, 480, Devices::Camera::DcmiPixelFormat::Rgb565);
            break;
        default:
            throw Core::ArgumentOutOfRangeException("There is no such resolution");
        }
        resolution_ = resolution;
    }

    // The picture size in use
    Resolution CurrentResolution() const { return resolution_; }

    // Pictures per second. The camera divides its clock in whole steps, so it takes
    // the nearest rate at or below the one asked for, and reading it back gives that
    // rate: at a 16 MHz clock 20, 10, 6.7, 5 and so on.
    double FrameRate() { return MaxFrameRate() * (TableClockDivider + 1) / ((ReadRegister(Clkrc) & 0x3F) + 1); }
    void FrameRate(double value) {
        if (!(value > 0)) {
            throw Core::ArgumentOutOfRangeException("The frame rate must be more than 0");
        }
        // rate = top / (divider + 1); the smallest divider that does not go over value
        double top = MaxFrameRate() * (TableClockDivider + 1);
        int divider = static_cast<int>(std::ceil(top / value - 1e-9)) - 1;
        divider = std::clamp(divider, TableClockDivider, 0x3F);
        WriteRegister(Clkrc, static_cast<uint8_t>((ReadRegister(Clkrc) & 0xC0) | divider));
    }

    // Puts the camera in power-down, stops the board's camera clock, and frees the pins
    void Dispose() {
        if (disposed_) {
            return;
        }
        disposed_ = true;
        try {
            if (powerDownPin_ >= 0 && gpio_ != nullptr && gpio_->IsPinOpen(powerDownPin_)) {
                gpio_->Write(powerDownPin_, Devices::Gpio::PinValue::High);
                gpio_->ClosePin(powerDownPin_);
            }
            if (resetPin_ >= 0 && gpio_ != nullptr && gpio_->IsPinOpen(resetPin_)) {
                gpio_->ClosePin(resetPin_);
            }
            i2c_.Dispose();
            dcmi_.Disable();
        }
        catch (const std::exception&) {
            // given back as far as possible
        }
    }

private:
    // Registers
    static constexpr uint8_t Pid = 0x0A, Ver = 0x0B, Com7 = 0x12, Clkrc = 0x11;

    // The frame rate at the table's clock divider (CLKRC 1) per Hz of the camera
    // clock: 20 frames per second at 16 MHz, measured on EPM815 Dev
    static constexpr double FramesPerSecondPerHz = 20.0 / 16'000'000;
    static constexpr int TableClockDivider = 1;

    // VGA RGB565, from TinyCLR OS's Ov9655 driver (register, value). One change:
    // DBLV (0x6B) is 0x4A, not 0x5A: 0x5A bypasses the camera's internal 1.8 V
    // regulator, which turns the camera off on modules that do not feed 1.8 V (it
    // answers again only after a power cycle).
    static constexpr uint8_t Vga[] = {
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

    double MaxFrameRate() const { return clock_ * FramesPerSecondPerHz; }

    static void Sleep(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

    // SCCB: a write, then a separate read (no repeated start)
    uint8_t ReadRegister(uint8_t reg) {
        i2c_.WriteByte(reg);
        return i2c_.ReadByte();
    }

    void WriteRegister(uint8_t reg, uint8_t value) {
        const uint8_t data[2] = {reg, value};
        i2c_.Write(data);
    }

    Devices::Camera::DcmiController& dcmi_;
    Devices::Gpio::GpioController* gpio_;
    int resetPin_, powerDownPin_;
    int clock_;
    Devices::I2c::I2cDevice i2c_;
    Resolution resolution_ = Resolution::Vga;
    bool disposed_ = false;
};

}  // namespace GHIElectronics::Endpoint::Drivers::Omnivision::OV9655
