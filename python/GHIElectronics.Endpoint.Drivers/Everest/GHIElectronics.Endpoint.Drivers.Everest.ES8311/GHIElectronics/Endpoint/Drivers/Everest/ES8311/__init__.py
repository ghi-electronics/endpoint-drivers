"""Everest Semiconductor ES8311 mono audio codec (DAC + ADC) for GHI Endpoint.
The board sends audio over I2S (SAI); this driver sets the codec up over I2C.
The same API as .NET's GHIElectronics.Endpoint.Drivers.Everest.ES8311.

Ported from Espressif's esp_codec_dev (device/es8311/es8311.c),
Copyright 2023 Espressif Systems (Shanghai) CO LTD, Apache-2.0
(http://www.apache.org/licenses/LICENSE-2.0). Changed for Endpoint: the I2C
and GPIO calls, the API, and the volume mapping of esp_codec_dev moved here.

    from GHIElectronics.Endpoint.Core import I2cController
    from GHIElectronics.Endpoint.Pins import EPM815
    from GHIElectronics.Endpoint.Devices.Gpio import GpioController
    from GHIElectronics.Endpoint.Drivers.Everest.ES8311 import ES8311Controller

    I2cController.Initialize(EPM815.I2c.I2c4)
    gpio = GpioController()
    codec = ES8311Controller(EPM815.I2c.I2c4, gpio=gpio, paPin=EPM815.Gpio.Pin.PF14)
    codec.Configure(sampleRate=48000)   # MCLK = 256 x 48 kHz from the board
    codec.Enable(True)                  # codec on, amplifier on, unmuted
    codec.Volume = 70                   # 0 to 100
"""

import math

from GHIElectronics.Endpoint.Core import ArgumentException, ArgumentOutOfRangeException, IOException
from GHIElectronics.Endpoint.Devices.Gpio import PinMode, PinValue
from GHIElectronics.Endpoint.Devices.I2c import I2cConnectionSettings, I2cDevice

__all__ = ["ES8311Controller"]

# Registers
_RESET_00, _CLK_01, _CLK_02, _CLK_03, _CLK_04, _CLK_05 = 0x00, 0x01, 0x02, 0x03, 0x04, 0x05
_CLK_06, _CLK_07, _CLK_08, _SDP_IN_09, _SDP_OUT_0A, _SYSTEM_0B = 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B
_SYSTEM_0C, _SYSTEM_0D, _SYSTEM_0E, _SYSTEM_10, _SYSTEM_11, _SYSTEM_12 = 0x0C, 0x0D, 0x0E, 0x10, 0x11, 0x12
_SYSTEM_13, _SYSTEM_14, _ADC_15, _ADC_16, _ADC_17, _ADC_1B, _ADC_1C = 0x13, 0x14, 0x15, 0x16, 0x17, 0x1B, 0x1C
_DAC_31, _DAC_32, _DAC_37, _GPIO_44, _GP_45, _CHIP_ID1, _CHIP_ID2 = 0x31, 0x32, 0x37, 0x44, 0x45, 0xFD, 0xFE

# Clock coefficients: mclk, rate, pre_div, pre_multi, adc_div, dac_div, fs_mode, lrck_h, lrck_l, bclk_div, adc_osr, dac_osr
_COEFFICIENTS = (
    # 8k
    (12288000, 8000, 0x06, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (18432000, 8000, 0x03, 0x02, 0x03, 0x03, 0x00, 0x05, 0xff, 0x18, 0x10, 0x20),
    (16384000, 8000, 0x08, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (8192000, 8000, 0x04, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (6144000, 8000, 0x03, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (4096000, 8000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (3072000, 8000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (2048000, 8000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (1536000, 8000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (1024000, 8000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    # 11.025k
    (11289600, 11025, 0x04, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (5644800, 11025, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (2822400, 11025, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (1411200, 11025, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    # 12k
    (12288000, 12000, 0x04, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (6144000, 12000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (3072000, 12000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (1536000, 12000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    # 16k
    (12288000, 16000, 0x03, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (18432000, 16000, 0x03, 0x02, 0x03, 0x03, 0x00, 0x02, 0xff, 0x0c, 0x10, 0x20),
    (16384000, 16000, 0x04, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (8192000, 16000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (6144000, 16000, 0x03, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (4096000, 16000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (3072000, 16000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (2048000, 16000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (1536000, 16000, 0x03, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    (1024000, 16000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x20),
    # 22.05k
    (11289600, 22050, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (5644800, 22050, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (2822400, 22050, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (1411200, 22050, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    # 24k
    (12288000, 24000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (18432000, 24000, 0x03, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (6144000, 24000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (3072000, 24000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (1536000, 24000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    # 32k
    (12288000, 32000, 0x03, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (18432000, 32000, 0x03, 0x04, 0x03, 0x03, 0x00, 0x02, 0xff, 0x0c, 0x10, 0x10),
    (16384000, 32000, 0x02, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (8192000, 32000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (6144000, 32000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (4096000, 32000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (3072000, 32000, 0x03, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (2048000, 32000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (1536000, 32000, 0x03, 0x08, 0x01, 0x01, 0x01, 0x00, 0x7f, 0x02, 0x10, 0x10),
    (1024000, 32000, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    # 44.1k
    (11289600, 44100, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (5644800, 44100, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (2822400, 44100, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (1411200, 44100, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    # 48k
    (12288000, 48000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (18432000, 48000, 0x03, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (6144000, 48000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (3072000, 48000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (1536000, 48000, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    # 64k
    (12288000, 64000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (18432000, 64000, 0x03, 0x04, 0x03, 0x03, 0x01, 0x01, 0x7f, 0x06, 0x10, 0x10),
    (16384000, 64000, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (8192000, 64000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (6144000, 64000, 0x01, 0x04, 0x03, 0x03, 0x01, 0x01, 0x7f, 0x06, 0x10, 0x10),
    (4096000, 64000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (3072000, 64000, 0x01, 0x08, 0x03, 0x03, 0x01, 0x01, 0x7f, 0x06, 0x10, 0x10),
    (2048000, 64000, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (1536000, 64000, 0x01, 0x08, 0x01, 0x01, 0x01, 0x00, 0xbf, 0x03, 0x18, 0x18),
    (1024000, 64000, 0x01, 0x08, 0x01, 0x01, 0x01, 0x00, 0x7f, 0x02, 0x10, 0x10),
    # 88.2k
    (11289600, 88200, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (5644800, 88200, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (2822400, 88200, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (1411200, 88200, 0x01, 0x08, 0x01, 0x01, 0x01, 0x00, 0x7f, 0x02, 0x10, 0x10),
    # 96k
    (24576000, 96000, 0x02, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (12288000, 96000, 0x01, 0x02, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (18432000, 96000, 0x03, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (6144000, 96000, 0x01, 0x04, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (3072000, 96000, 0x01, 0x08, 0x01, 0x01, 0x00, 0x00, 0xff, 0x04, 0x10, 0x10),
    (1536000, 96000, 0x01, 0x08, 0x01, 0x01, 0x01, 0x00, 0x7f, 0x02, 0x10, 0x10),
)

# DAC volume register: 0x00 = -95.5 dB ... 0xFF = +32 dB
_MIN_VOLUME_DB, _MAX_VOLUME_DB = -95.5, 32.0


class ES8311Controller:
    """ES8311 codec set up over I2C. The board's SAI carries the audio."""

    DefaultAddress = 0x18
    """7-bit I2C address with CE low (0x30 in 8-bit form). CE high: 0x19."""

    def __init__(self, i2cBus, address=DefaultAddress, gpio=None, paPin=-1, paActiveHigh=True):
        """i2cBus: I2C bus number (for example EPM815.I2c.I2c4)
        address: 7-bit address: 0x18 (CE low) or 0x19
        gpio: a GpioController for the amplifier enable pin; owned by the caller
        paPin: amplifier enable pin (PA_EN), or -1 when there is none
        paActiveHigh: the amplifier is on when the pin is high"""
        self._i2c = I2cDevice.Create(I2cConnectionSettings(i2cBus, address))
        self._gpio = gpio
        self._paPin = paPin
        self._paActiveHigh = paActiveHigh
        self._useMclk = True
        self._volume = 70
        self._enabled = False
        self.HardwareGainDb = 20 * math.log10(3.3 / 5.0)
        """Amplifier gain in dB, from the board's amplifier and DAC supply
        voltages (20 log(dac / pa) + gain, as esp_codec_dev). The kit's 5 V
        amplifier and 3.3 V codec give -3.6 dB. Used by Volume."""

        if paPin >= 0:
            if gpio is None:
                raise ArgumentException("A GpioController is needed for the amplifier pin")
            gpio.OpenPin(paPin, PinMode.Output)
            self._set_amplifier(False)

    @property
    def Enabled(self):
        """The codec is set up (Configure) and running (Enable(True))."""
        return self._enabled

    @property
    def ChipId(self):
        """Chip ID registers 0xFD and 0xFE: 0x8311 for an ES8311"""
        return (self.ReadRegister(_CHIP_ID1) << 8) | self.ReadRegister(_CHIP_ID2)

    def Configure(self, sampleRate, mclkPerSample=256, bitsPerSample=16, useMclk=True, dacReference=True):
        """Sets the codec up for I2S, as the board's slave (the board makes
        MCLK, bit clock and frame clock). Call before Enable.

        sampleRate: frame clock in Hz
        mclkPerSample: MCLK / sample rate (256 on Endpoint's SAI)
        bitsPerSample: 16, 24 or 32
        useMclk: False: the codec makes its clock from the bit clock (no MCLK wire)
        dacReference: put the DAC output on the ADC's right channel (echo-cancel reference)"""
        coefficient = self._find_coefficient(sampleRate * mclkPerSample, sampleRate)
        if coefficient is None:
            raise ArgumentException(
                f"The ES8311 cannot run {sampleRate} Hz with a {sampleRate * mclkPerSample} Hz MCLK")
        self._useMclk = useMclk

        # es8311_open
        if self.ReadRegister(_SYSTEM_0D) != 0xFA:
            self.WriteRegister(_SYSTEM_0D, 0xFA)
        # I2C noise immunity; written twice because the first write after power-up can fail
        self._write(_GPIO_44, 0x08, retry=True)
        self.WriteRegister(_GPIO_44, 0x08)

        self.WriteRegister(_CLK_01, 0x30)
        self.WriteRegister(_CLK_02, 0x00)
        self.WriteRegister(_CLK_03, 0x10)
        self.WriteRegister(_ADC_16, 0x24)
        self.WriteRegister(_CLK_04, 0x10)
        self.WriteRegister(_CLK_05, 0x00)
        self.WriteRegister(_SYSTEM_0B, 0x00)
        self.WriteRegister(_SYSTEM_0C, 0x00)
        self.WriteRegister(_SYSTEM_10, 0x1F)
        self.WriteRegister(_SYSTEM_11, 0x7F)
        self.WriteRegister(_RESET_00, 0x80)

        self.WriteRegister(_RESET_00, self.ReadRegister(_RESET_00) & 0xBF)  # slave
        self.WriteRegister(_CLK_01, self._clock_manager_01())                # MCLK source, not inverted
        self.WriteRegister(_CLK_06, self.ReadRegister(_CLK_06) & ~0x20 & 0xFF)  # SCLK not inverted

        self.WriteRegister(_SYSTEM_13, 0x10)
        self.WriteRegister(_ADC_1B, 0x0A)
        self.WriteRegister(_ADC_1C, 0x6A)
        # 0x58: ADC left = microphone, ADC right = DAC output (reference)
        self.WriteRegister(_GPIO_44, 0x58 if dacReference else 0x08)

        # es8311_set_fs: bits, I2S format, clocks
        dac_interface = self.ReadRegister(_SDP_IN_09)
        adc_interface = self.ReadRegister(_SDP_OUT_0A)
        if bitsPerSample == 16:
            dac_interface |= 0x0C
            adc_interface |= 0x0C
        elif bitsPerSample == 24:
            dac_interface &= ~0x1C & 0xFF
            adc_interface &= ~0x1C & 0xFF
        elif bitsPerSample == 32:
            dac_interface |= 0x10
            adc_interface |= 0x10
        else:
            raise ArgumentOutOfRangeException("bitsPerSample: 16, 24 or 32")
        dac_interface &= 0xFC  # I2S
        adc_interface &= 0xFC
        self.WriteRegister(_SDP_IN_09, dac_interface)
        self.WriteRegister(_SDP_OUT_0A, adc_interface)

        self._configure_clocks(coefficient, sampleRate)

    def Enable(self, enable):
        """Turns the DAC and ADC on (unmuted, amplifier on) or off (low power)"""
        if enable == self._enabled:
            return
        if enable:
            self._start()
            self._set_amplifier(True)
            self.Mute = False
            self.Volume = self._volume
        else:
            self.Mute = True
            self._set_amplifier(False)
            self._suspend()
        self._enabled = enable

    @property
    def Volume(self):
        """Output volume 0 to 100 (esp_codec_dev's curve: 0 = off, 1..100 = -50..0 dB)"""
        return self._volume

    @Volume.setter
    def Volume(self, value):
        if value < 0 or value > 100:
            raise ArgumentOutOfRangeException("Volume: 0 to 100")
        self._volume = value
        db = -96.0 if value == 0 else -50.0 + 50.0 * value / 100.0
        self.SetVolumeDb(db)

    def SetVolumeDb(self, db):
        """Output level in dB at the speaker (the amplifier's gain is taken off)"""
        db -= self.HardwareGainDb
        if db >= _MAX_VOLUME_DB:
            register = 0xFF
        elif db <= _MIN_VOLUME_DB:
            register = 0x00
        else:
            register = int((db - _MIN_VOLUME_DB) * 255.0 / (_MAX_VOLUME_DB - _MIN_VOLUME_DB))
        self.WriteRegister(_DAC_32, register)

    def _set_mute(self, value):
        v = self.ReadRegister(_DAC_31) & 0x9F
        self.WriteRegister(_DAC_31, v | 0x60 if value else v)

    Mute = property(fset=_set_mute, doc="Mutes the DAC (the codec keeps running). Write only, as in .NET.")

    def SetMicrophoneGainDb(self, db):
        """The codec's own microphone input gain, 0 to 42 dB in 6 dB steps"""
        step = 0 if db < 6 else 7 if db >= 42 else int(db / 6)
        self.WriteRegister(_ADC_16, step)

    def ReadRegister(self, register):
        data = bytearray(1)
        self._i2c.WriteRead(bytes([register]), data)
        return data[0]

    def WriteRegister(self, register, value):
        self._write(register, value, retry=False)

    def _write(self, register, value, retry):
        try:
            self._i2c.Write(bytes([register, value & 0xFF]))
        except IOException:
            if not retry:
                raise
            self._i2c.Write(bytes([register, value & 0xFF]))

    @staticmethod
    def _find_coefficient(mclk, rate):
        for c in _COEFFICIENTS:
            if c[0] == mclk and c[1] == rate:
                return c
        return None

    def _clock_manager_01(self):
        v = 0x3F
        if not self._useMclk:
            v |= 0x80  # internal MCLK from SCLK
        return v

    def _configure_clocks(self, c, sampleRate):
        pre_div, pre_multi, adc_div, dac_div, fs_mode, lrck_h, lrck_l, bclk_div, adc_osr, dac_osr = c[2:]

        v = self.ReadRegister(_CLK_02) & 0x07
        v |= (pre_div - 1) << 5
        multiplier = {2: 1, 4: 2, 8: 3}.get(pre_multi, 0)
        if not self._useMclk:
            multiplier = 2 if sampleRate == 8000 else 3
        v |= multiplier << 3
        self.WriteRegister(_CLK_02, v)

        self.WriteRegister(_CLK_05, ((adc_div - 1) << 4) | (dac_div - 1))

        v = self.ReadRegister(_CLK_03) & 0x80
        v |= (fs_mode << 6) | adc_osr
        self.WriteRegister(_CLK_03, v)

        v = self.ReadRegister(_CLK_04) & 0x80
        v |= dac_osr
        self.WriteRegister(_CLK_04, v)

        v = self.ReadRegister(_CLK_07) & 0xC0
        v |= lrck_h
        self.WriteRegister(_CLK_07, v)

        self.WriteRegister(_CLK_08, lrck_l)

        v = self.ReadRegister(_CLK_06) & 0xE0
        v |= bclk_div - 1 if bclk_div < 19 else bclk_div
        self.WriteRegister(_CLK_06, v)

    # es8311_start in DAC mode, as the kit: the ADC's serial output stays off, so
    # it cannot fight the ES7210 if both data outputs share one wire
    def _start(self):
        self.WriteRegister(_RESET_00, 0x80)  # slave
        self.WriteRegister(_CLK_01, self._clock_manager_01())

        self.WriteRegister(_SDP_IN_09, self.ReadRegister(_SDP_IN_09) & 0xBF)

        self.WriteRegister(_ADC_17, 0xBF)
        self.WriteRegister(_SYSTEM_0E, 0x02)
        self.WriteRegister(_SYSTEM_12, 0x00)
        self.WriteRegister(_SYSTEM_14, 0x1A)
        self.WriteRegister(_SYSTEM_14, self.ReadRegister(_SYSTEM_14) & ~0x40 & 0xFF)  # analog microphone
        self.WriteRegister(_SYSTEM_0D, 0x01)
        self.WriteRegister(_ADC_15, 0x40)
        self.WriteRegister(_DAC_37, 0x08)
        self.WriteRegister(_GP_45, 0x00)

    def _suspend(self):
        for register, value in ((_DAC_32, 0x00), (_ADC_17, 0x00), (_SYSTEM_0E, 0xFF), (_SYSTEM_12, 0x02),
                                (_SYSTEM_14, 0x00), (_SYSTEM_0D, 0xFA), (_ADC_15, 0x00), (_CLK_02, 0x10),
                                (_RESET_00, 0x00), (_RESET_00, 0x1F), (_CLK_01, 0x30), (_CLK_01, 0x00),
                                (_GP_45, 0x00), (_SYSTEM_0D, 0xFC), (_CLK_02, 0x00)):
            self.WriteRegister(register, value)

    def _set_amplifier(self, on):
        if self._paPin >= 0:
            self._gpio.Write(self._paPin, PinValue.High if on == self._paActiveHigh else PinValue.Low)

    def Dispose(self):
        try:
            if self._enabled:
                self.Enable(False)
        except IOException:
            pass  # the codec may be gone (unpowered); still free the pins
        if self._paPin >= 0 and self._gpio.IsPinOpen(self._paPin):
            self._gpio.ClosePin(self._paPin)
        self._i2c.Dispose()

    def __enter__(self):
        return self

    def __exit__(self, *exception):
        self.Dispose()