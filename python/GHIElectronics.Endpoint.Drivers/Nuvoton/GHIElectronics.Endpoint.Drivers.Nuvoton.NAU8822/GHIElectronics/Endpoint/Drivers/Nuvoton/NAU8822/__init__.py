"""Nuvoton NAU8822 stereo audio codec (DAC + ADC, headphone and speaker
drivers, microphone preamplifier) for GHI Endpoint. EPN256 has one on board,
on I2C2 at 0x1A, wired to its I2S0. The board sends audio over I2S (SAI);
this driver sets the codec up over I2C. Written from Nuvoton's NAU8822
datasheet (Rev 3.3). The same API as .NET's
GHIElectronics.Endpoint.Drivers.Nuvoton.NAU8822.

    from GHIElectronics.Endpoint.Core import I2cController
    from GHIElectronics.Endpoint.Pins import EPN256
    from GHIElectronics.Endpoint.Drivers.Nuvoton.NAU8822 import NAU8822Controller

    I2cController.Initialize(EPN256.I2c.I2c2)
    codec = NAU8822Controller(EPN256.I2c.I2c2)
    codec.Configure(sampleRate=48000)   # MCLK = 256 x 48 kHz from the board
    codec.Enable(True)                  # codec on, unmuted
    codec.Volume = 70                   # 0 to 100
    codec.SetMicrophoneGainDb(30)
"""

import time

from GHIElectronics.Endpoint.Core import (ArgumentException, ArgumentOutOfRangeException,
                                          InvalidOperationException, IOException)
from GHIElectronics.Endpoint.Devices.I2c import I2cConnectionSettings, I2cDevice

__all__ = ["NAU8822Controller"]

# Registers (9-bit values)
_RESET, _POWER1, _POWER2, _POWER3, _AUDIO_INTERFACE, _COMPANDING = 0, 1, 2, 3, 4, 5
_CLOCK1, _CLOCK2, _DAC_CONTROL, _ADC_CONTROL = 6, 7, 10, 14
_RIGHT_SPEAKER_SUBMIX, _LEFT_PGA_GAIN, _RIGHT_PGA_GAIN, _LEFT_ADC_BOOST, _RIGHT_ADC_BOOST = 43, 45, 46, 47, 48
_OUTPUT_CONTROL, _LEFT_HEADPHONE_VOLUME, _RIGHT_HEADPHONE_VOLUME = 49, 52, 53
_LEFT_SPEAKER_VOLUME, _RIGHT_SPEAKER_VOLUME, _DEVICE_ID = 54, 55, 63

# Power 1: VREF through 80 kOhm (slow charge, no pop), analog bias, tie-off buffer
_POWER1_REFERENCE = 0x00D
# Power 1 running: also the microphone bias and both AUX mixers
_POWER1_ON = 0x0DD
# Power 2: headphone drivers, ADC boost stages, PGAs, ADCs
_POWER2_ON = 0x1BF
# Power 3: AUXOUT and speaker drivers, main mixers, DACs
_POWER3_ON = 0x1EF

# Output control: thermal shutdown on, outputs not boosted (speaker supply up to 3.6 V)
_OUTPUT_CONTROL_VALUE = 0x002

_VOLUME_UPDATE, _OUTPUT_MUTE, _SOFT_MUTE = 0x100, 0x040, 0x040
# DAC 128x oversampling (lower noise); ADC high-pass filter on and 128x oversampling
_DAC_CONTROL_VALUE, _ADC_CONTROL_VALUE = 0x008, 0x108

# Headphone and speaker volume: 0 = -57 dB ... 63 = +6 dB, 1 dB steps
_MIN_VOLUME_DB, _MAX_VOLUME_DB = -57.0, 6.0
# Microphone PGA: 0 = -12 dB ... 63 = +35.25 dB, 0.75 dB steps; the boost stage adds 20 dB
_MIN_PGA_DB, _MAX_PGA_DB, _BOOST_DB = -12.0, 35.25, 20.0

# Sample-rate field (R7 SMPLR): it sets the filters, not the rate
_FILTER_RATES = (48000, 32000, 24000, 16000, 12000, 8000)
# MCLK divider (R6 MCLKSEL): MCLK / divider = 256 x the sample rate
_MCLK_DIVIDERS = (1, 1.5, 2, 3, 4, 6, 8, 12)
_WORD_LENGTHS = {16: 0, 20: 1, 24: 2, 32: 3}


def _clamp(value, low, high):
    return max(low, min(high, value))


class NAU8822Controller:
    """NAU8822 codec set up over I2C. The board's SAI carries the audio."""

    DefaultAddress = 0x1A
    """The NAU8822's 7-bit I2C address, fixed by the chip (0x34 in 8-bit form)"""

    def __init__(self, i2cBus, address=DefaultAddress, bridgedSpeaker=True):
        """i2cBus: I2C bus number (EPN256.I2c.I2c2 for EPN256's codec)
        address: 7-bit address (the NAU8822's is fixed at 0x1A)
        bridgedSpeaker: the speaker is wired across LSPKOUT and RSPKOUT
            (bridge-tied load), as on EPN256: the right speaker output then
            plays inverted, so the speaker gets twice the swing. False for two
            speakers, each to ground."""
        self._i2c = I2cDevice.Create(I2cConnectionSettings(i2cBus, address))
        self._bridgedSpeaker = bridgedSpeaker
        self._volume = 70
        self._mute = False
        self._configured = False
        self._enabled = False

    @property
    def Enabled(self):
        """The codec is set up (Configure) and running (Enable(True))."""
        return self._enabled

    @property
    def ChipId(self):
        """Device ID register (R63): 0x01A for a NAU8822"""
        return self.ReadRegister(_DEVICE_ID)

    def Configure(self, sampleRate, mclkPerSample=256, bitsPerSample=16):
        """Resets the codec and sets it up for I2S, as the board's slave (the
        board makes MCLK, bit clock and frame clock). The outputs stay off
        until Enable. Takes about 250 ms: the codec's reference voltage
        charges slowly so the outputs do not pop.

        sampleRate: frame clock in Hz, 8000 to 48000
        mclkPerSample: MCLK / sample rate (256 on Endpoint's SAI)
        bitsPerSample: 16, 20, 24 or 32"""
        if not 8000 <= sampleRate <= 48000:
            raise ArgumentOutOfRangeException(f"sampleRate: 8000 to 48000 Hz (got {sampleRate})")
        divider = mclkPerSample / 256.0
        if divider not in _MCLK_DIVIDERS:
            raise ArgumentException(
                f"The NAU8822 cannot run from MCLK = {mclkPerSample} x the sample rate: "
                "use 256, 384, 512, 768, 1024, 1536, 2048 or 3072")
        mclk_select = _MCLK_DIVIDERS.index(divider)
        if bitsPerSample not in _WORD_LENGTHS:
            raise ArgumentOutOfRangeException(f"bitsPerSample: 16, 20, 24 or 32 (got {bitsPerSample})")
        word_length = _WORD_LENGTHS[bitsPerSample]

        # The first transfer after power-up can fail while the bus settles
        self._write(_RESET, 0, retry=True)
        chip_id = self.ReadRegister(_DEVICE_ID)
        if chip_id != 0x01A:
            raise IOException(f"No NAU8822 on the bus: device ID 0x{chip_id:03X}, not 0x01A")
        self._enabled = False

        # Outputs muted and off while the codec starts (datasheet section 11.2)
        self.WriteRegister(_OUTPUT_CONTROL, _OUTPUT_CONTROL_VALUE)
        self._write_output_volume(_LEFT_HEADPHONE_VOLUME, _RIGHT_HEADPHONE_VOLUME, 0, True)
        self._write_output_volume(_LEFT_SPEAKER_VOLUME, _RIGHT_SPEAKER_VOLUME, 0, True)
        self.WriteRegister(_POWER1, 0x004)               # tie-off buffer first
        self.WriteRegister(_POWER1, _POWER1_REFERENCE)   # then VREF, slowly
        time.sleep(0.25)

        self.WriteRegister(_AUDIO_INTERFACE, (word_length << 5) | (0b10 << 3))  # I2S
        self.WriteRegister(_COMPANDING, 0)
        self.WriteRegister(_CLOCK1, mclk_select << 5)    # MCLK pin, no PLL, slave
        self.WriteRegister(_CLOCK2, self._filter_rate(sampleRate) << 1)
        self.WriteRegister(_DAC_CONTROL, _DAC_CONTROL_VALUE | (_SOFT_MUTE if self._mute else 0))
        self.WriteRegister(_ADC_CONTROL, _ADC_CONTROL_VALUE)
        self.WriteRegister(_RIGHT_SPEAKER_SUBMIX, 0x010 if self._bridgedSpeaker else 0x000)
        self._configured = True

    def Enable(self, enable):
        """Turns the codec's DAC, ADC, microphone input and outputs on (at
        Volume) or off (muted, low power)."""
        enable = bool(enable)
        if enable == self._enabled:
            return
        if not self._configured:
            raise InvalidOperationException("Call Configure first")
        if enable:
            self.WriteRegister(_POWER1, _POWER1_ON)
            self.WriteRegister(_POWER2, _POWER2_ON)
            self.WriteRegister(_POWER3, _POWER3_ON)
            self._enabled = True
            self.Volume = self._volume
        else:
            self._write_output_volume(_LEFT_HEADPHONE_VOLUME, _RIGHT_HEADPHONE_VOLUME, 0, True)
            self._write_output_volume(_LEFT_SPEAKER_VOLUME, _RIGHT_SPEAKER_VOLUME, 0, True)
            self.WriteRegister(_POWER3, 0)
            self.WriteRegister(_POWER2, 0)
            self.WriteRegister(_POWER1, _POWER1_REFERENCE)  # VREF stays up: no pop at the next Enable
            self._enabled = False

    @property
    def Volume(self):
        """Headphone and speaker volume, 0 to 100 (0 = off, 1..100 = -50..0 dB,
        the same curve as ES8311Controller). Kept while the codec is off."""
        return self._volume

    @Volume.setter
    def Volume(self, value):
        if value < 0 or value > 100:
            raise ArgumentOutOfRangeException(f"Volume: 0 to 100 (got {value})")
        self._volume = value
        if self._enabled:
            if value == 0:
                self._write_output_volume(_LEFT_HEADPHONE_VOLUME, _RIGHT_HEADPHONE_VOLUME, 0, True)
                self._write_output_volume(_LEFT_SPEAKER_VOLUME, _RIGHT_SPEAKER_VOLUME, 0, True)
            else:
                self.SetVolumeDb(-50.0 + 50.0 * value / 100.0)

    def SetVolumeDb(self, db):
        """Headphone and speaker level in dB, -57 to +6 in 1 dB steps"""
        step = int(round(_clamp(db, _MIN_VOLUME_DB, _MAX_VOLUME_DB) - _MIN_VOLUME_DB))
        self._write_output_volume(_LEFT_HEADPHONE_VOLUME, _RIGHT_HEADPHONE_VOLUME, step, False)
        self._write_output_volume(_LEFT_SPEAKER_VOLUME, _RIGHT_SPEAKER_VOLUME, step, False)

    @property
    def Mute(self):
        """Mutes the DAC, ramping down so there is no click (the codec keeps running)"""
        return self._mute

    @Mute.setter
    def Mute(self, value):
        self._mute = bool(value)
        if self._configured:
            self.WriteRegister(_DAC_CONTROL, _DAC_CONTROL_VALUE | (_SOFT_MUTE if self._mute else 0))

    def SetMicrophoneGainDb(self, db):
        """The codec's microphone gain, -12 to +55.25 dB: the PGA (-12 to
        +35.25 dB in 0.75 dB steps), plus its 20 dB boost stage above that.
        The reset value is +20 dB."""
        db = _clamp(db, _MIN_PGA_DB, _MAX_PGA_DB + _BOOST_DB)
        boost = db > _MAX_PGA_DB
        if boost:
            db -= _BOOST_DB
        step = int(round((db - _MIN_PGA_DB) / 0.75))
        self.WriteRegister(_LEFT_ADC_BOOST, 0x100 if boost else 0x000)
        self.WriteRegister(_RIGHT_ADC_BOOST, 0x100 if boost else 0x000)
        self.WriteRegister(_LEFT_PGA_GAIN, step)
        self.WriteRegister(_RIGHT_PGA_GAIN, _VOLUME_UPDATE | step)   # both sides change together

    def ReadRegister(self, register):
        """Reads a 9-bit register"""
        data = bytearray(2)
        self._i2c.WriteRead(bytes([(register << 1) & 0xFF]), data)
        return ((data[0] & 1) << 8) | data[1]

    def WriteRegister(self, register, value):
        """Writes a 9-bit register"""
        self._write(register, value, retry=False)

    def _write(self, register, value, retry):
        if not 0 <= register <= 0x7F or not 0 <= value <= 0x1FF:
            raise ArgumentOutOfRangeException("Registers 0 to 127, values 0 to 0x1FF")
        data = bytes([(register << 1) | (value >> 8), value & 0xFF])
        try:
            self._i2c.Write(data)
        except IOException:
            if not retry:
                raise
            time.sleep(0.001)
            self._i2c.Write(data)

    def _write_output_volume(self, left, right, step, muted):
        # Left without the update bit, then right with it: both sides change together
        value = step | (_OUTPUT_MUTE if muted else 0)
        self.WriteRegister(left, value)
        self.WriteRegister(right, _VOLUME_UPDATE | value)

    @staticmethod
    def _filter_rate(sampleRate):
        return min(range(len(_FILTER_RATES)), key=lambda i: abs(_FILTER_RATES[i] - sampleRate))

    def Dispose(self):
        try:
            if self._enabled:
                self.Enable(False)
        except IOException:
            pass  # the codec may be gone (unpowered); still free the bus
        self._i2c.Dispose()

    def __enter__(self):
        return self

    def __exit__(self, *exception):
        self.Dispose()
