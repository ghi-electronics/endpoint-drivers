"""Everest Semiconductor ES7210 4-channel microphone ADC for GHI Endpoint.
The board receives audio over I2S/TDM (SAI); this driver sets the ADC up over
I2C. The same API as .NET's GHIElectronics.Endpoint.Drivers.Everest.ES7210.

Ported from Espressif's esp_codec_dev (device/es7210/es7210.c),
Copyright 2023 Espressif Systems (Shanghai) CO LTD, Apache-2.0
(http://www.apache.org/licenses/LICENSE-2.0). Changed for Endpoint: the I2C
calls and the API.

With 3 or 4 microphones on, the ES7210 sends them in TDM slots 0 to 3 on one
data line; with 1 or 2 it sends standard I2S (left/right).

    from GHIElectronics.Endpoint.Core import I2cController
    from GHIElectronics.Endpoint.Pins import EPM815
    from GHIElectronics.Endpoint.Drivers.Everest.ES7210 import ES7210Controller

    I2cController.Initialize(EPM815.I2c.I2c4)
    adc = ES7210Controller(EPM815.I2c.I2c4)
    adc.Configure(sampleRate=48000)     # all 4 inputs, TDM, 16 bits
    adc.SetGainDb(30)                   # as the LAFVIN kit
    adc.Enable(True)
"""

from enum import IntFlag

from GHIElectronics.Endpoint.Core import (ArgumentException, ArgumentOutOfRangeException,
                                          InvalidOperationException, IOException)
from GHIElectronics.Endpoint.Devices.I2c import I2cConnectionSettings, I2cDevice

__all__ = ["ES7210Controller"]

# Registers
_RESET_00, _CLOCK_OFF_01, _MAIN_CLOCK_02, _POWER_DOWN_06, _OSR_07, _MODE_CONFIG_08 = 0x00, 0x01, 0x02, 0x06, 0x07, 0x08
_TIME_CONTROL0_09, _TIME_CONTROL1_0A, _SDP_INTERFACE1_11, _SDP_INTERFACE2_12 = 0x09, 0x0A, 0x11, 0x12
_ADC34_MUTE_RANGE_14, _ADC12_MUTE_RANGE_15 = 0x14, 0x15
_ADC34_HPF2_20, _ADC34_HPF1_21, _ADC12_HPF1_22, _ADC12_HPF2_23 = 0x20, 0x21, 0x22, 0x23
_ANALOG_40, _MIC12_BIAS_41, _MIC34_BIAS_42, _MIC1_GAIN_43 = 0x40, 0x41, 0x42, 0x43
_MIC1_POWER_47, _MIC2_POWER_48, _MIC3_POWER_49, _MIC4_POWER_4A = 0x47, 0x48, 0x49, 0x4A
_MIC12_POWER_4B, _MIC34_POWER_4C, _CHIP_ID1, _CHIP_ID2 = 0x4B, 0x4C, 0x3D, 0x3E


class ES7210Controller:
    """ES7210 microphone ADC set up over I2C. The board's SAI carries the audio."""

    DefaultAddress = 0x41
    """7-bit I2C address with AD1 = 0, AD0 = 1 (0x82 in 8-bit form, as the LAFVIN kit). Others: 0x40 to 0x43."""

    class Microphones(IntFlag):
        Mic1 = 0x01
        Mic2 = 0x02
        Mic3 = 0x04
        Mic4 = 0x08
        All = 0x0F

    def __init__(self, i2cBus, address=DefaultAddress):
        """i2cBus: I2C bus number (for example EPM815.I2c.I2c4)
        address: 7-bit address, 0x40 to 0x43"""
        self._i2c = I2cDevice.Create(I2cConnectionSettings(i2cBus, address))
        self._microphones = ES7210Controller.Microphones.All
        self._gain = 10  # 30 dB
        self._clockOffRegister = 0
        self._configured = False
        self._enabled = False

    @property
    def Enabled(self):
        """The ADC is set up (Configure) and running (Enable(True))."""
        return self._enabled

    @property
    def ChipId(self):
        """Chip ID registers 0x3D and 0x3E: 0x7210 for an ES7210"""
        return (self.ReadRegister(_CHIP_ID1) << 8) | self.ReadRegister(_CHIP_ID2)

    def Configure(self, sampleRate=48000, microphones=None, bitsPerSample=16):
        """Sets the ADC up as the board's slave (the board makes MCLK, bit
        clock and frame clock), I2S format. Call before Enable.

        sampleRate: frame clock in Hz (any rate with MCLK = 256 x rate)
        microphones: inputs to turn on (default all four); 3 or 4 inputs use TDM
        bitsPerSample: bits per TDM slot or I2S channel: 16, 24 or 32"""
        if microphones is None:
            microphones = ES7210Controller.Microphones.All
        if microphones == 0:
            raise ArgumentException("Turn on at least one microphone")
        self._microphones = ES7210Controller.Microphones(microphones)

        # es7210_open (slave mode: the clock dividers follow MCLK, as on the kit)
        self.WriteRegister(_RESET_00, 0xFF)
        self.WriteRegister(_RESET_00, 0x41)
        self.WriteRegister(_CLOCK_OFF_01, 0x3F)
        self.WriteRegister(_TIME_CONTROL0_09, 0x30)  # chip state cycle
        self.WriteRegister(_TIME_CONTROL1_0A, 0x30)  # power-on state cycle
        self.WriteRegister(_ADC12_HPF2_23, 0x2A)     # high-pass filters
        self.WriteRegister(_ADC12_HPF1_22, 0x0A)
        self.WriteRegister(_ADC34_HPF2_20, 0x0A)
        self.WriteRegister(_ADC34_HPF1_21, 0x2A)
        self._update_register(_MODE_CONFIG_08, 0x01, 0x00)  # slave
        self.WriteRegister(_ANALOG_40, 0x43)                # VDDA 3.3 V, VMID 5 kOhm start
        self.WriteRegister(_MIC12_BIAS_41, 0x70)            # microphone bias 2.87 V
        self.WriteRegister(_MIC34_BIAS_42, 0x70)
        self.WriteRegister(_OSR_07, 0x20)
        self.WriteRegister(_MAIN_CLOCK_02, 0xC1)            # DLL, doubler, divide by 1; clears the state
        self._select_microphones()
        self.SetGainDb(30)
        self._clockOffRegister = self.ReadRegister(_CLOCK_OFF_01)

        # es7210_set_fs: bits, I2S format (the sample rate needs nothing in slave mode)
        bits = {16: 0x60, 24: 0x00, 32: 0x80}
        if bitsPerSample not in bits:
            raise ArgumentOutOfRangeException("bitsPerSample: 16, 24 or 32")
        iface = (self.ReadRegister(_SDP_INTERFACE1_11) & 0x1F) | bits[bitsPerSample]
        iface &= 0xFC  # I2S
        self.WriteRegister(_SDP_INTERFACE1_11, iface)

        _ = sampleRate  # kept for the API: slave mode needs no rate setting
        self._configured = True

    def Enable(self, enable):
        """Turns the microphones and ADC on or off (low power)"""
        if not self._configured:
            raise InvalidOperationException("Call Configure first")
        if enable == self._enabled:
            return
        if enable:
            self.WriteRegister(_CLOCK_OFF_01, self._clockOffRegister)
            self.WriteRegister(_POWER_DOWN_06, 0x00)
            self.WriteRegister(_ANALOG_40, 0x43)
            for register in (_MIC1_POWER_47, _MIC2_POWER_48, _MIC3_POWER_49, _MIC4_POWER_4A):
                self.WriteRegister(register, 0x08)
            self._select_microphones()
            self.WriteRegister(_ANALOG_40, 0x43)
            self.WriteRegister(_RESET_00, 0x71)
            self.WriteRegister(_RESET_00, 0x41)
        else:
            for register in (_MIC1_POWER_47, _MIC2_POWER_48, _MIC3_POWER_49, _MIC4_POWER_4A,
                             _MIC12_POWER_4B, _MIC34_POWER_4C):
                self.WriteRegister(register, 0xFF)
            self.WriteRegister(_ANALOG_40, 0xC0)
            self.WriteRegister(_CLOCK_OFF_01, 0x7F)
            self.WriteRegister(_POWER_DOWN_06, 0x07)
        self._enabled = enable

    def SetGainDb(self, db, which=None):
        """Analog gain of the turned-on inputs, 0 to 37.5 dB (3 dB steps to
        33 dB, then 34.5, 36 and 37.5 dB). which: the inputs to change (default: all)"""
        if which is None:
            which = ES7210Controller.Microphones.All
        self._gain = self._gain_code(db)
        for i in range(4):
            mic = 1 << i
            if (self._microphones & mic) and (which & mic):
                self._update_register(_MIC1_GAIN_43 + i, 0x0F, self._gain)

    def _set_mute(self, value):
        v = 0x03 if value else 0x00
        self._update_register(_ADC34_MUTE_RANGE_14, 0x03, v)
        self._update_register(_ADC12_MUTE_RANGE_15, 0x03, v)

    Mute = property(fset=_set_mute, doc="Mutes or unmutes all four ADC channels. Write only, as in .NET.")

    def ReadRegister(self, register):
        data = bytearray(1)
        self._i2c.WriteRead(bytes([register]), data)
        return data[0]

    def WriteRegister(self, register, value):
        self._i2c.Write(bytes([register, value & 0xFF]))

    def _update_register(self, register, mask, value):
        self.WriteRegister(register, (self.ReadRegister(register) & ~mask & 0xFF) | (value & mask))

    # get_db of esp_codec_dev
    @staticmethod
    def _gain_code(db):
        db += 0.5
        if db < 33:
            return 0 if db < 3 else int(db / 3)
        return 10 if db < 34.5 else 12 if db < 36 else 13 if db < 37 else 14

    # es7210_mic_select
    def _select_microphones(self):
        for i in range(4):
            self._update_register(_MIC1_GAIN_43 + i, 0x10, 0x00)
        self.WriteRegister(_MIC12_POWER_4B, 0xFF)
        self.WriteRegister(_MIC34_POWER_4C, 0xFF)

        for i in range(4):
            if not (self._microphones & (1 << i)):
                continue
            mic12 = i < 2
            self._update_register(_CLOCK_OFF_01, 0x0B if mic12 else 0x15, 0x00)
            self.WriteRegister(_MIC12_POWER_4B if mic12 else _MIC34_POWER_4C, 0x00)
            self._update_register(_MIC1_GAIN_43 + i, 0x10, 0x10)
            self._update_register(_MIC1_GAIN_43 + i, 0x0F, self._gain)

        count = bin(int(self._microphones)).count("1")
        self.WriteRegister(_SDP_INTERFACE2_12, 0x02 if count >= 3 else 0x00)  # TDM with 3 or 4 inputs

    def Dispose(self):
        try:
            if self._enabled:
                self.Enable(False)
        except IOException:
            pass  # the ADC may be gone (unpowered)
        self._i2c.Dispose()

    def __enter__(self):
        return self

    def __exit__(self, *exception):
        self.Dispose()