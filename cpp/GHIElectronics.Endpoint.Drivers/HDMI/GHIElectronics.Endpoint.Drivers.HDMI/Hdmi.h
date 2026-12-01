// HDMI framebuffer display for GHI Endpoint (C/C++): writes to /dev/fb0 and
// pixels appear on the attached HDMI monitor. Works on any board whose GPU
// firmware (or DRM/vc4 driver) exposes an HDMI framebuffer at /dev/fb0:
// Raspberry Pi today. No pins, no bus, no board-specific knowledge. The same
// API as .NET's GHIElectronics.Endpoint.Drivers.HDMI. Header-only; drop this
// file next to main.cpp.
//
// Subclass of Devices::Display::DisplayController, so user code treats HDMI
// exactly like the parallel LCD on Endpoint boards or the ST7735 / SSD1306 panels:
//
//     #include <endpoint.h>
//     #include "Hdmi.h"
//
//     GHIElectronics::Endpoint::Drivers::HDMI::HdmiController display;
//     display.Enable();
//     display.Flush(pixels.data(), pixels.size(), GHIElectronics::Endpoint::Devices::Display::PixelFormat::Format16bppRgb565);
//
// The framebuffer geometry (width, height, bpp, stride) is read from
// /sys/class/graphics/fb0 at Enable, so a changed config.txt (hdmi_mode,
// framebuffer_width/height) is picked up by the next Enable.
#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include <endpoint.h>

namespace GHIElectronics::Endpoint::Drivers::HDMI {

class HdmiController : public Devices::Display::DisplayController {
public:
    using Devices::Display::DisplayController::Flush;
    using PixelFormat = Devices::Display::PixelFormat;

    HdmiController() = default;
    ~HdmiController() override { Dispose(); }
    HdmiController(const HdmiController&) = delete;
    HdmiController& operator=(const HdmiController&) = delete;

    int Width() const override { return width_; }
    int Height() const override { return height_; }
    bool IsEnabled() const override { return fd_ >= 0; }

    // Opens /dev/fb0 and reads the live framebuffer geometry from /sys/class/graphics/fb0.
    void Enable() override {
        if (fd_ >= 0) return;
        ReadSize("virtual_size", width_, height_);
        bpp_ = ReadInt("bits_per_pixel", 32);
        stride_ = ReadInt("stride", width_ * (bpp_ / 8));
        fd_ = ::open("/dev/fb0", O_WRONLY);
        if (fd_ < 0) {
            throw Core::IOException("Cannot open /dev/fb0: " + std::string(std::strerror(errno)));
        }
    }

    // Closes /dev/fb0. The HDMI output keeps showing whatever was last written.
    void Disable() override {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    void Dispose() { Disable(); }

    // Blits a rectangle, converting the source pixels to the framebuffer's bpp (16, 24 or 32).
    void Flush(const uint8_t* pixels, size_t length, PixelFormat format, int x, int y, int rectWidth,
               int rectHeight) override {
        if (fd_ < 0) {
            throw Core::InvalidOperationException("Flush called before Enable");
        }
        if (x < 0 || y < 0 || rectWidth <= 0 || rectHeight <= 0 || x + rectWidth > width_ || y + rectHeight > height_) {
            throw Core::ArgumentException("Flush rectangle is outside the panel");
        }
        int sourceBytes = format == PixelFormat::Format16bppRgb565 ? 2
                          : format == PixelFormat::Format24bppRgb ? 3
                          : (format == PixelFormat::Format32bppRgb || format == PixelFormat::Format32bppArgb) ? 4
                                                                                                             : 0;
        if (sourceBytes == 0) {
            throw Core::NotSupportedException("Unsupported source pixel format");
        }
        size_t sourceStride = static_cast<size_t>(rectWidth) * sourceBytes;
        if (length < sourceStride * rectHeight) {
            throw Core::ArgumentException("Pixel buffer is smaller than the rectangle");
        }
        int bytesPerPixel = bpp_ / 8;
        std::vector<uint8_t> row(static_cast<size_t>(rectWidth) * bytesPerPixel);
        for (int r = 0; r < rectHeight; r++) {
            ConvertRow(pixels + r * sourceStride, row.data(), format, bpp_, rectWidth);
            off_t at = static_cast<off_t>(y + r) * stride_ + static_cast<off_t>(x) * bytesPerPixel;
            if (::pwrite(fd_, row.data(), row.size(), at) != static_cast<ssize_t>(row.size())) {
                throw Core::IOException("Cannot write /dev/fb0: " + std::string(std::strerror(errno)));
            }
        }
    }

private:
    static int ReadInt(const char* name, int fallback) {
        std::ifstream f(std::string("/sys/class/graphics/fb0/") + name);
        int value = 0;
        return (f >> value) ? value : fallback;
    }

    static void ReadSize(const char* name, int& w, int& h) {
        w = h = 0;  // Enable still opens fb0; the program can check Width / Height
        std::ifstream f(std::string("/sys/class/graphics/fb0/") + name);
        char comma = 0;
        int pw = 0, ph = 0;
        if (f >> pw >> comma >> ph && comma == ',') {
            w = pw;
            h = ph;
        }
    }

    // One row of source pixels to the target bpp, the same conversions as the
    // built-in parallel display so HDMI behaves identically for the same formats
    static void ConvertRow(const uint8_t* src, uint8_t* dst, PixelFormat format, int targetBpp, int pixels) {
        bool is32 = format == PixelFormat::Format32bppRgb || format == PixelFormat::Format32bppArgb;
        if (targetBpp == 16) {
            if (format == PixelFormat::Format16bppRgb565) {
                std::memcpy(dst, src, static_cast<size_t>(pixels) * 2);
                return;
            }
            int srcBpp = format == PixelFormat::Format24bppRgb ? 3 : is32 ? 4 : 0;
            if (srcBpp == 0) throw Core::NotSupportedException("Cannot convert this format to RGB565");
            for (int p = 0; p < pixels; p++) {
                uint8_t b = src[p * srcBpp + 0], g = src[p * srcBpp + 1], r = src[p * srcBpp + 2];
                uint16_t v = static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
                dst[p * 2 + 0] = static_cast<uint8_t>(v & 0xFF);
                dst[p * 2 + 1] = static_cast<uint8_t>(v >> 8);
            }
            return;
        }
        if (targetBpp == 24) {
            if (format == PixelFormat::Format24bppRgb) {
                std::memcpy(dst, src, static_cast<size_t>(pixels) * 3);
                return;
            }
            if (is32) {
                for (int p = 0; p < pixels; p++) {
                    dst[p * 3 + 0] = src[p * 4 + 0];
                    dst[p * 3 + 1] = src[p * 4 + 1];
                    dst[p * 3 + 2] = src[p * 4 + 2];
                }
                return;
            }
        }
        if (targetBpp == 32) {
            // BGRX8888 target. Byte 0 = B, 1 = G, 2 = R, 3 = X.
            if (format == PixelFormat::Format16bppRgb565) {
                for (int p = 0; p < pixels; p++) {
                    uint8_t lo = src[p * 2 + 0], hi = src[p * 2 + 1];
                    int r5 = (hi >> 3) & 0x1F;
                    int g6 = ((hi & 0x07) << 3) | ((lo >> 5) & 0x07);
                    int b5 = lo & 0x1F;
                    dst[p * 4 + 0] = static_cast<uint8_t>((b5 << 3) | (b5 >> 2));
                    dst[p * 4 + 1] = static_cast<uint8_t>((g6 << 2) | (g6 >> 4));
                    dst[p * 4 + 2] = static_cast<uint8_t>((r5 << 3) | (r5 >> 2));
                    dst[p * 4 + 3] = 0;
                }
                return;
            }
            if (format == PixelFormat::Format24bppRgb) {
                for (int p = 0; p < pixels; p++) {
                    dst[p * 4 + 0] = src[p * 3 + 0];
                    dst[p * 4 + 1] = src[p * 3 + 1];
                    dst[p * 4 + 2] = src[p * 3 + 2];
                    dst[p * 4 + 3] = 0;
                }
                return;
            }
            if (is32) {
                std::memcpy(dst, src, static_cast<size_t>(pixels) * 4);
                return;
            }
        }
        throw Core::NotSupportedException("Cannot convert this format to " + std::to_string(targetBpp) + " bpp");
    }

    int fd_ = -1;
    int width_ = 0, height_ = 0, bpp_ = 0, stride_ = 0;
};

}  // namespace GHIElectronics::Endpoint::Drivers::HDMI