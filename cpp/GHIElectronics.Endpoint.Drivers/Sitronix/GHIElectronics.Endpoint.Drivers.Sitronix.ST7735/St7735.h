// Sitronix ST7735 128x160 (or 160x128 rotated) SPI TFT driver for GHI Endpoint (C/C++).
// Subclass of Devices::Display::DisplayController, so applications use the
// same Enable / Flush pattern as the built-in parallel panel. The same API as
// .NET's GHIElectronics.Endpoint.Drivers.Sitronix.ST7735. Header-only; drop
// this file next to main.cpp. The caller passes in an already-opened SpiDevice
// plus a GpioController.
//
//     #include <endpoint.h>
//     #include "St7735.h"
//
//     using namespace GHIElectronics::Endpoint;
//     using namespace GHIElectronics::Endpoint::Drivers::Sitronix::ST7735;
//
//     Core::SpiController::Initialize(Core::EPM815::Spi::Spi1);
//     Devices::Gpio::GpioController gpio;
//     auto spi = Devices::Spi::SpiDevice::Create(ST7735Controller::GetConnectionSettings(Core::EPM815::Spi::Spi1));
//     ST7735Controller tft(std::move(spi), Core::EPM815::Gpio::Pin::PA14, Core::EPM815::Gpio::Pin::PA10,
//                          Core::EPM815::Gpio::Pin::PF4, gpio);
//     tft.Enable();
//     tft.Flush(rgb565.data(), rgb565.size());
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <span>
#include <thread>

#include <endpoint.h>

namespace GHIElectronics::Endpoint::Drivers::Sitronix::ST7735 {

enum class ST7735CommandId : uint8_t {
    // System
    NOP = 0x00, SWRESET = 0x01, RDDID = 0x04, RDDST = 0x09,
    RDDPM = 0x0A, RDDMADCTL = 0x0B, RDDCOLMOD = 0x0C, RDDIM = 0x0D, RDDSM = 0x0E,
    SLPIN = 0x10, SLPOUT = 0x11, PTLON = 0x12, NORON = 0x13,
    INVOFF = 0x20, INVON = 0x21, GAMSET = 0x26, DISPOFF = 0x28, DISPON = 0x29,
    CASET = 0x2A, RASET = 0x2B, RAMWR = 0x2C, RAMRD = 0x2E,
    PTLAR = 0x30, TEOFF = 0x34, TEON = 0x35, MADCTL = 0x36,
    IDMOFF = 0x38, IDMON = 0x39, COLMOD = 0x3A,
    RDID1 = 0xDA, RDID2 = 0xDB, RDID3 = 0xDC,
    // Panel
    FRMCTR1 = 0xB1, FRMCTR2 = 0xB2, FRMCTR3 = 0xB3,
    INVCTR = 0xB4, DISSET5 = 0xB6,
    PWCTR1 = 0xC0, PWCTR2 = 0xC1, PWCTR3 = 0xC2, PWCTR4 = 0xC3, PWCTR5 = 0xC4,
    VMCTR1 = 0xC5, VMOFCTR = 0xC7,
    WRID2 = 0xD1, WRID3 = 0xD2,
    NVCTR1 = 0xD9, NVCTR2 = 0xDE, NVCTR3 = 0xDF,
    GAMCTRP1 = 0xE0, GAMCTRN1 = 0xE1,
};

enum class DataFormat { Rgb565 = 0, Rgb444 = 1 };

class ST7735Controller : public Devices::Display::DisplayController {
public:
    using Devices::Display::DisplayController::Flush;

    // Default SPI settings for the ST7735: Mode 3, 8 MHz, CS line 0.
    static Devices::Spi::SpiConnectionSettings GetConnectionSettings(int busId) {
        Devices::Spi::SpiConnectionSettings settings(busId, 0);
        settings.Mode = Devices::Spi::SpiMode::Mode3;
        settings.ClockFrequency = 8'000'000;
        return settings;
    }

    // The driver opens the CS / DC / reset pins and releases them on Dispose.
    // gpio is owned by the caller. Pass -1 for reset if the panel has no reset pin wired.
    ST7735Controller(Devices::Spi::SpiDevice spi, int cs, int dc, int reset, Devices::Gpio::GpioController& gpio)
        : spi_(std::move(spi)), gpio_(gpio), cs_(cs), dc_(dc), reset_(reset) {
        gpio_.OpenPin(cs_, Devices::Gpio::PinMode::Output);
        gpio_.OpenPin(dc_, Devices::Gpio::PinMode::Output);
        if (reset_ >= 0) gpio_.OpenPin(reset_, Devices::Gpio::PinMode::Output);
        gpio_.Write(cs_, Devices::Gpio::PinValue::High);
    }

    // No reset line
    ST7735Controller(Devices::Spi::SpiDevice spi, int cs, int dc, Devices::Gpio::GpioController& gpio)
        : ST7735Controller(std::move(spi), cs, dc, -1, gpio) {}

    ~ST7735Controller() override { Dispose(); }

    ::GHIElectronics::Endpoint::Drivers::Sitronix::ST7735::DataFormat DataFormat() const { return dataFormat_; }

    int Width() const override { return rowColumnSwapped_ ? 160 : 128; }
    int Height() const override { return rowColumnSwapped_ ? 128 : 160; }
    bool IsEnabled() const override { return enabled_; }

    void Enable() override {
        HardReset();
        Initialize();
        SetDataFormat(DataFormat::Rgb565);
        SetDataAccessControl(true, false, false, false);
        SetDrawWindow(0, 0, Width() - 1, Height() - 1);
        SendCommand(ST7735CommandId::DISPON);
        enabled_ = true;
    }

    void Disable() override {
        if (!enabled_) return;
        SendCommand(ST7735CommandId::DISPOFF);
        enabled_ = false;
    }

    void Flush(const uint8_t* pixels, size_t length, Devices::Display::PixelFormat format, int x, int y, int width,
               int height) override {
        if (format != Devices::Display::PixelFormat::Format16bppRgb565) {
            throw Core::NotSupportedException("ST7735Controller only supports Format16bppRgb565 today.");
        }
        SetDrawWindow(x, y, x + width - 1, y + height - 1);
        SendCommand(ST7735CommandId::RAMWR);
        gpio_.Write(dc_, Devices::Gpio::PinValue::High);
        SpiWrite(std::span<const uint8_t>(pixels, length));
    }

    void Dispose() {
        if (disposed_) return;
        disposed_ = true;
        try { Disable(); } catch (...) {}
        try { gpio_.ClosePin(cs_); } catch (...) {}
        try { gpio_.ClosePin(dc_); } catch (...) {}
        if (reset_ >= 0) { try { gpio_.ClosePin(reset_); } catch (...) {} }
        try { spi_.Dispose(); } catch (...) {}
    }

    void SetDataAccessControl(bool swapRowColumn, bool invertRow, bool invertColumn, bool useBgrPanel) {
        uint8_t value = 0;
        if (useBgrPanel) value |= 0b0000'1000;
        if (swapRowColumn) value |= 0b0010'0000;
        if (invertColumn) value |= 0b0100'0000;
        if (invertRow) value |= 0b1000'0000;
        SendCommand(ST7735CommandId::MADCTL);
        SendData({value});
        rowColumnSwapped_ = swapRowColumn;
    }

    void SetDataFormat(::GHIElectronics::Endpoint::Drivers::Sitronix::ST7735::DataFormat dataFormat) {
        SendCommand(ST7735CommandId::COLMOD);
        SendData({static_cast<uint8_t>(dataFormat == DataFormat::Rgb444 ? 0x03 : 0x05)});
        dataFormat_ = dataFormat;
    }

private:
    static constexpr size_t SpiChunk = 4096;

    void HardReset() {
        if (reset_ < 0) return;
        gpio_.Write(reset_, Devices::Gpio::PinValue::Low);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        gpio_.Write(reset_, Devices::Gpio::PinValue::High);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    void Initialize() {
        using C = ST7735CommandId;
        for (int i = 0; i < 2; i++) {
            SendCommand(C::SWRESET);
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            SendCommand(C::SLPOUT);
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            Command(C::FRMCTR1, {0x01, 0x2C, 0x2D});
            Command(C::FRMCTR2, {0x01, 0x2C, 0x2D});
            Command(C::FRMCTR3, {0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D});
            Command(C::INVCTR, {0x07});
            Command(C::PWCTR1, {0xA2, 0x02, 0x84});
            Command(C::PWCTR2, {0xC5});
            Command(C::PWCTR3, {0x0A, 0x00});
            Command(C::PWCTR4, {0x8A, 0x2A});
            Command(C::PWCTR5, {0x8A, 0xEE});
            Command(C::VMCTR1, {0x0E});
            Command(C::GAMCTRP1, {0x0F, 0x1A, 0x0F, 0x18, 0x2F, 0x28, 0x20, 0x22,
                                  0x1F, 0x1B, 0x23, 0x37, 0x00, 0x07, 0x02, 0x10});
            Command(C::GAMCTRN1, {0x0F, 0x1B, 0x0F, 0x17, 0x33, 0x2C, 0x29, 0x2E,
                                  0x30, 0x30, 0x39, 0x3F, 0x00, 0x07, 0x03, 0x10});
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    // A command and its data, one data byte at a time as the .NET driver sends them
    void Command(ST7735CommandId command, std::initializer_list<uint8_t> data) {
        SendCommand(command);
        for (uint8_t value : data) SendData({value});
    }

    void SetDrawWindow(int x, int y, int xEnd, int yEnd) {
        SendCommand(ST7735CommandId::CASET);
        SendData({0, static_cast<uint8_t>(x), 0, static_cast<uint8_t>(xEnd)});
        SendCommand(ST7735CommandId::RASET);
        SendData({0, static_cast<uint8_t>(y), 0, static_cast<uint8_t>(yEnd)});
    }

    void SendCommand(ST7735CommandId command) {
        uint8_t value = static_cast<uint8_t>(command);
        gpio_.Write(dc_, Devices::Gpio::PinValue::Low);
        SpiWrite(std::span<const uint8_t>(&value, 1));
    }

    void SendData(std::initializer_list<uint8_t> data) {
        gpio_.Write(dc_, Devices::Gpio::PinValue::High);
        SpiWrite(std::span<const uint8_t>(data.begin(), data.size()));
    }

    void SpiWrite(std::span<const uint8_t> buffer) {
        gpio_.Write(cs_, Devices::Gpio::PinValue::Low);
        try {
            for (size_t offset = 0; offset < buffer.size(); offset += SpiChunk) {
                spi_.Write(buffer.subspan(offset, std::min(SpiChunk, buffer.size() - offset)));
            }
        }
        catch (...) {
            gpio_.Write(cs_, Devices::Gpio::PinValue::High);
            throw;
        }
        gpio_.Write(cs_, Devices::Gpio::PinValue::High);
    }

    Devices::Spi::SpiDevice spi_;
    Devices::Gpio::GpioController& gpio_;
    int cs_, dc_, reset_;
    ::GHIElectronics::Endpoint::Drivers::Sitronix::ST7735::DataFormat dataFormat_ = DataFormat::Rgb565;
    bool rowColumnSwapped_ = false;
    bool enabled_ = false;
    bool disposed_ = false;
};

}  // namespace GHIElectronics::Endpoint::Drivers::Sitronix::ST7735