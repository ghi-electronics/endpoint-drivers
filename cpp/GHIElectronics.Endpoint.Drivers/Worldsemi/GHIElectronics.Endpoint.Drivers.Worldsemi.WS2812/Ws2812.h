// Worldsemi WS2812 (NeoPixel) LED driver for GHI Endpoint (C/C++). A strip or
// panel of any width and height is a display: WS2812Controller is a subclass
// of Devices::Display::DisplayController, so applications draw with the same
// Enable / Flush pattern as any other display. A strip of 32 LEDs is 32 x 1,
// an 8 x 8 panel is 8 x 8. The LED data timing is played by DigitalSignal, so
// it is exact whatever the program is doing. The same API as .NET's
// GHIElectronics.Endpoint.Drivers.Worldsemi.WS2812. Header-only; drop this
// file next to main.cpp.
//
//     #include <endpoint.h>
//     #include "Ws2812.h"
//
//     using namespace GHIElectronics::Endpoint;
//     using namespace GHIElectronics::Endpoint::Drivers::Worldsemi::WS2812;
//
//     Devices::Gpio::GpioController gpio;
//     WS2812Controller leds(gpio.OpenPin(Core::EPM815::Gpio::Pin::PH10), 8, 8);
//     leds.SetBrightness(0.1);
//     leds.Enable();
//     leds.Flush(rgb565.data(), rgb565.size());   // 8 * 8 * 2 bytes
#pragma once

#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <endpoint.h>

namespace GHIElectronics::Endpoint::Drivers::Worldsemi::WS2812 {

// Worldsemi WS2812 (NeoPixel) LEDs: a strip or panel of any width and height,
// driven from one of the pins DigitalSignal supports. Call Enable after
// construction, then Flush to show pixels. One pin drives up to
// MaximumLedCount() LEDs.
class WS2812Controller : public Devices::Display::DisplayController {
public:
    using Devices::Display::DisplayController::Flush;

    // width x height is the size of the strip or panel: 32 x 1 is a strip of
    // 32 LEDs. The pin must be one DigitalSignal supports; it is used by this
    // controller until Dispose, then it is a normal pin again.
    WS2812Controller(const Devices::Gpio::GpioPin& pin, int width, int height) {
        if (width <= 0) throw Core::ArgumentOutOfRangeException("Width must be at least 1.");
        if (height <= 0) throw Core::ArgumentOutOfRangeException("Height must be at least 1.");

        signal_ = std::make_unique<Devices::Signals::DigitalSignal>(pin);
        maximum_ = signal_->Capacity() / DurationsPerLed;
        if (width * height > maximum_) {
            signal_.reset();
            throw Core::ArgumentException(std::to_string(width) + " x " + std::to_string(height) + " is " +
                                          std::to_string(width * height) + " LEDs; one pin drives up to " +
                                          std::to_string(maximum_) + ".");
        }

        width_ = width;
        height_ = height;
        pixels_.assign(static_cast<size_t>(width) * height * 3, 0);
        chainToPixel_.assign(static_cast<size_t>(width) * height, 0);
        durations_.assign(static_cast<size_t>(width) * height * DurationsPerLed + 1, 0);  // plus the reset time
        SetDataAccessControl(false, false, false, false);
    }

    WS2812Controller(const WS2812Controller&) = delete;
    WS2812Controller& operator=(const WS2812Controller&) = delete;

    ~WS2812Controller() override { Dispose(); }

    int Width() const override { return width_; }
    int Height() const override { return height_; }
    bool IsEnabled() const override { return enabled_; }

    // The most LEDs one pin can drive.
    int MaximumLedCount() const { return maximum_; }

    // Scales every color, from 0.0 (off) to 1.0 (full, the default). A WS2812
    // draws up to 60 mA at full white, so a lower brightness also lowers the
    // power the LEDs need. Takes effect on the next Flush.
    double Brightness() const { return brightness_; }
    void SetBrightness(double value) {
        if (value < 0.0 || value > 1.0) throw Core::ArgumentOutOfRangeException("Brightness is from 0.0 to 1.0.");
        brightness_ = value;
    }

    // Tells the controller how the LEDs are chained, the same way the SPI
    // displays set their scan direction. With all false, the first LED is the
    // top-left pixel and the chain runs left to right, then top to bottom.
    //   swapRowColumn: the chain runs top to bottom first, one column after the other.
    //   invertRow:     the chain starts at the bottom: rows run bottom to top.
    //   invertColumn:  the chain starts at the right: columns run right to left.
    //   useBgrPanel:   red and blue are swapped, for LEDs that take blue where red is expected.
    //   zigzag:        every second row (or column, with swapRowColumn) runs the other way,
    //                  as on many flexible panels.
    void SetDataAccessControl(bool swapRowColumn, bool invertRow, bool invertColumn, bool useBgrPanel,
                              bool zigzag = false) {
        for (int led = 0; led < width_ * height_; led++) {
            int row, column;
            if (swapRowColumn) {
                column = led / height_;
                row = led % height_;
                if (zigzag && column % 2 == 1) row = height_ - 1 - row;
            } else {
                row = led / width_;
                column = led % width_;
                if (zigzag && row % 2 == 1) column = width_ - 1 - column;
            }
            if (invertRow) row = height_ - 1 - row;
            if (invertColumn) column = width_ - 1 - column;
            chainToPixel_[led] = row * width_ + column;
        }
        useBgr_ = useBgrPanel;
    }

    // Turns the LEDs on, showing the last pixels flushed (all off at first).
    void Enable() override {
        CheckOpen();
        enabled_ = true;
        Send();
    }

    // Turns every LED off. The pixels are kept for the next Enable.
    void Disable() override {
        if (!enabled_ || !signal_) return;
        enabled_ = false;
        Send();
    }

    // Updates a region of the LEDs. The source is Format16bppRgb565 or
    // Format24bppRgb (blue, green, red bytes). Returns when the LEDs show the
    // new frame.
    void Flush(const uint8_t* pixels, size_t length, Devices::Display::PixelFormat format, int x, int y, int width,
               int height) override {
        CheckOpen();
        int bytesPerPixel;
        if (format == Devices::Display::PixelFormat::Format16bppRgb565) {
            bytesPerPixel = 2;
        } else if (format == Devices::Display::PixelFormat::Format24bppRgb) {
            bytesPerPixel = 3;
        } else {
            throw Core::NotSupportedException("WS2812Controller supports Format16bppRgb565 and Format24bppRgb.");
        }
        if (x < 0 || y < 0 || width <= 0 || height <= 0 || x + width > width_ || y + height > height_) {
            throw Core::ArgumentException("Flush region outside the LEDs.");
        }
        if (length < static_cast<size_t>(width) * height * bytesPerPixel) {
            throw Core::ArgumentException("Pixel buffer is smaller than the region.");
        }

        for (int row = 0; row < height; row++) {
            for (int column = 0; column < width; column++) {
                size_t source = (static_cast<size_t>(row) * width + column) * bytesPerPixel;
                size_t target = (static_cast<size_t>(y + row) * width_ + x + column) * 3;
                if (bytesPerPixel == 2) {
                    int value = pixels[source] | (pixels[source + 1] << 8);
                    int red = (value >> 11) & 0x1F;
                    int green = (value >> 5) & 0x3F;
                    int blue = value & 0x1F;
                    pixels_[target] = static_cast<uint8_t>((red << 3) | (red >> 2));
                    pixels_[target + 1] = static_cast<uint8_t>((green << 2) | (green >> 4));
                    pixels_[target + 2] = static_cast<uint8_t>((blue << 3) | (blue >> 2));
                } else {
                    pixels_[target] = pixels[source + 2];
                    pixels_[target + 1] = pixels[source + 1];
                    pixels_[target + 2] = pixels[source];
                }
            }
        }

        if (enabled_) Send();
    }

    void Dispose() {
        if (!signal_) return;
        try {
            Disable();
        } catch (...) {
            // Closing anyway
        }
        signal_.reset();
    }

private:
    // WS2812 bit timing, in nanoseconds
    static constexpr int64_t ZeroHigh = 400;
    static constexpr int64_t ZeroLow = 850;
    static constexpr int64_t OneHigh = 800;
    static constexpr int64_t OneLow = 450;
    // Low time that ends a frame and makes the LEDs show it
    static constexpr int64_t ResetLow = 300000;
    // 24 bits per LED, a high and a low time each
    static constexpr int DurationsPerLed = 48;

    void CheckOpen() const {
        if (!signal_) throw Core::ObjectDisposedException("WS2812Controller");
    }

    // Plays one frame: the reset low time, then 24 bits per LED, green, red,
    // blue, most significant bit first. The last low time is left out: the
    // pin stays low after the signal, which ends the frame.
    void Send() {
        int scale = enabled_ ? static_cast<int>(std::lround(brightness_ * 256)) : 0;
        size_t index = 0;
        durations_[index++] = ResetLow;
        for (int pixel : chainToPixel_) {
            size_t at = static_cast<size_t>(pixel) * 3;
            int red = pixels_[at] * scale >> 8;
            int green = pixels_[at + 1] * scale >> 8;
            int blue = pixels_[at + 2] * scale >> 8;
            if (useBgr_) std::swap(red, blue);
            Encode(green, index);
            Encode(red, index);
            Encode(blue, index);
        }

        signal_->Generate(durations_.data(), index - 1, Devices::Gpio::PinValue::Low);
        if (!signal_->WaitForFinished(std::chrono::seconds(1))) {
            signal_->Abort();
            throw Core::TimeoutException("The LED frame did not finish.");
        }
    }

    void Encode(int value, size_t& index) {
        for (int bit = 0x80; bit != 0; bit >>= 1) {
            bool one = (value & bit) != 0;
            durations_[index++] = one ? OneHigh : ZeroHigh;
            durations_[index++] = one ? OneLow : ZeroLow;
        }
    }

    std::unique_ptr<Devices::Signals::DigitalSignal> signal_;
    int width_ = 0;
    int height_ = 0;
    int maximum_ = 0;
    std::vector<uint8_t> pixels_;     // red, green, blue per pixel, row by row
    std::vector<int> chainToPixel_;   // which pixel each LED in the chain shows
    std::vector<int64_t> durations_;
    bool useBgr_ = false;
    bool enabled_ = false;
    double brightness_ = 1.0;
};

}  // namespace GHIElectronics::Endpoint::Drivers::Worldsemi::WS2812
