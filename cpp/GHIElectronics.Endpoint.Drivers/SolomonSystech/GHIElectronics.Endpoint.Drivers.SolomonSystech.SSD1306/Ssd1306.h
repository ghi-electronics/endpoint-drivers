// Solomon Systech SSD1306 I2C 128x64 OLED driver for GHI Endpoint (C/C++).
// Subclass of Devices::Display::DisplayController, so applications use the
// same Enable / Flush pattern as the built-in parallel panel. The OLED is
// monochrome: Flush takes RGB565 and lights any non-black pixel. The same API
// as .NET's GHIElectronics.Endpoint.Drivers.SolomonSystech.SSD1306.
// Header-only; drop this file next to main.cpp.
//
//     #include <endpoint.h>
//     #include "Ssd1306.h"
//
//     using namespace GHIElectronics::Endpoint;
//     using namespace GHIElectronics::Endpoint::Drivers::SolomonSystech::SSD1306;
//
//     Core::I2cController::Initialize(Core::EPDomino24::I2c::I2c1);
//     auto i2c = Devices::I2c::I2cDevice::Create(SSD1306Controller::GetConnectionSettings(Core::EPDomino24::I2c::I2c1));
//     SSD1306Controller oled(std::move(i2c));
//     oled.Enable();
//     oled.Flush(rgb565.data(), rgb565.size());   // 128 * 64 * 2 bytes
#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <span>

#include <endpoint.h>

namespace GHIElectronics::Endpoint::Drivers::SolomonSystech::SSD1306 {

class SSD1306Controller : public Devices::Display::DisplayController {
public:
    using Devices::Display::DisplayController::Flush;

    // Default I2C settings for the SSD1306: 7-bit address 0x3C.
    static Devices::I2c::I2cConnectionSettings GetConnectionSettings(int busId) {
        return Devices::I2c::I2cConnectionSettings(busId, 0x3C);
    }

    // i2c is released on Dispose
    explicit SSD1306Controller(Devices::I2c::I2cDevice i2c) : i2c_(std::move(i2c)) {
        vram_[0] = 0x40;  // Co=0, D/C#=1 (data): the control byte prefixes the pixels
    }

    ~SSD1306Controller() override { Dispose(); }

    int Width() const override { return PanelWidth; }
    int Height() const override { return PanelHeight; }
    bool IsEnabled() const override { return enabled_; }

    void Enable() override {
        Initialize();
        enabled_ = true;
    }

    void Disable() override {
        if (!enabled_) return;
        SendCommand(0xAE);  // display off
        enabled_ = false;
    }

    // Source must be Format16bppRgb565; any non-zero pixel lights the cell.
    // The whole VRAM is sent on every call, even for a partial region.
    void Flush(const uint8_t* pixels, size_t length, Devices::Display::PixelFormat format, int x, int y, int width,
               int height) override {
        if (format != Devices::Display::PixelFormat::Format16bppRgb565) {
            throw Core::NotSupportedException("SSD1306Controller only supports Format16bppRgb565 today.");
        }
        if (x < 0 || y < 0 || width <= 0 || height <= 0 || x + width > PanelWidth || y + height > PanelHeight) {
            throw Core::ArgumentException("Flush region outside the panel");
        }
        if (length < static_cast<size_t>(width) * height * 2) {
            throw Core::ArgumentException("Pixel buffer is smaller than the region");
        }
        for (int row = 0; row < height; row++) {
            int panelY = y + row;
            int page = panelY >> 3;
            uint8_t mask = static_cast<uint8_t>(1 << (panelY & 7));
            size_t source = static_cast<size_t>(row) * width * 2;
            for (int col = 0; col < width; col++) {
                uint16_t px = static_cast<uint16_t>(pixels[source + col * 2] | (pixels[source + col * 2 + 1] << 8));
                uint8_t& cell = vram_[1 + page * PanelWidth + (x + col)];
                cell = px != 0 ? (cell | mask) : (cell & static_cast<uint8_t>(~mask));
            }
        }
        i2c_.Write(vram_);
    }

    // Pushes a pre-packed VRAM blob (SSD1306 native page/column format,
    // Width * Height / 8 bytes). Faster than the RGB565 path when the caller
    // already has the panel's native layout.
    void DrawBufferNative(std::span<const uint8_t> buffer) {
        if (buffer.size() > VramBytes) {
            throw Core::ArgumentException("Buffer exceeds panel VRAM");
        }
        std::memcpy(&vram_[1], buffer.data(), buffer.size());
        i2c_.Write(vram_);
    }

    // Inverts the display (hardware-level inversion).
    void SetColorFormat(bool invert) { SendCommand(invert ? 0xA7 : 0xA6); }

    void Dispose() {
        if (disposed_) return;
        disposed_ = true;
        try { Disable(); } catch (...) {}
        try { i2c_.Dispose(); } catch (...) {}
    }

private:
    static constexpr int PanelWidth = 128, PanelHeight = 64, Pages = PanelHeight / 8;
    static constexpr size_t VramBytes = PanelWidth * Pages;  // 1024

    void Initialize() {
        static constexpr uint8_t commands[] = {
            0xAE,               // display off
            0x00,               // low column address
            0x10,               // high column address
            0x40,               // start line address
            0x81, 0xCF,         // contrast
            0xA1,               // segment re-map 127 -> 0
            0xA6,               // normal display (not inverted)
            0xA8, 0x3F,         // multiplex ratio 1/64
            0xD3, 0x00,         // display offset = 0
            0xD5, 0x80,         // clock divide / osc freq
            0xD9, 0xF1,         // pre-charge period
            0xDA, 0x12,         // com pins hw config
            0xDB, 0x40,         // vcomh deselect level
            0x8D, 0x14,         // charge pump enable
            0xAF,               // display on
            0xC8,               // COM output scan dir remap
            0x20, 0x00,         // horizontal addressing
            0x21, 0, PanelWidth - 1,
            0x22, 0, Pages - 1,
        };
        for (uint8_t command : commands) SendCommand(command);
    }

    void SendCommand(uint8_t command) {
        uint8_t data[2] = {0x00, command};  // Co=0, D/C#=0 (command)
        i2c_.Write(data);
    }

    Devices::I2c::I2cDevice i2c_;
    std::array<uint8_t, VramBytes + 1> vram_{};
    bool enabled_ = false;
    bool disposed_ = false;
};

}  // namespace GHIElectronics::Endpoint::Drivers::SolomonSystech::SSD1306