#include "TouchSound.h"

#include <Arduino.h>
#include <Wire.h>
#include <driver/i2s_std.h>
#include <math.h>
#include "Board_IO.h"

namespace {
constexpr uint8_t codecAddress = 0x18;
constexpr unsigned sampleRate = 48000;
constexpr unsigned chunkFrames = 96;
enum class Cue : uint8_t { None, Click, Error };
QueueHandle_t cues;
i2s_chan_handle_t audio;
Cue requested;

bool writeRegister(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(codecAddress);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

int readRegister(uint8_t reg) {
  Wire.beginTransmission(codecAddress);
  Wire.write(reg);
  if (Wire.endTransmission(false) || Wire.requestFrom(codecAddress, uint8_t(1)) != 1) return -1;
  return Wire.read();
}

bool configureCodec() {
  if (!writeRegister(0x00, 0x1f)) return false;
  delay(20);
  // ES8311 slave, Philips I2S stereo slots, 16-bit samples. The codec takes
  // its clock from the 1.536 MHz BCLK because the board has no MCLK trace.
  // Clock tuple and power-on order follow Espressif's ES8311 BSP.
  const uint8_t registers[][2] = {
    {0x00, 0x00}, {0x00, 0x80}, {0x01, 0xbf}, {0x02, 0x18}, {0x03, 0x10},
    {0x04, 0x10}, {0x05, 0x00}, {0x06, 0x03}, {0x07, 0x00}, {0x08, 0xff},
    {0x09, 0x0c}, {0x0a, 0x0c}, {0x0d, 0x01}, {0x0e, 0x02}, {0x12, 0x00},
    {0x13, 0x10}, {0x1c, 0x6a}, {0x37, 0x08}, {0x32, 0xa0}, {0x31, 0x00},
  };
  for (const auto &reg : registers) {
    if (!writeRegister(reg[0], reg[1])) return false;
  }
  return readRegister(0x01) == 0xbf && readRegister(0x09) == 0x0c &&
         readRegister(0x32) == 0xa0;
}

bool tone(unsigned frequency, unsigned durationMs, int amplitude) {
  const unsigned frames = durationMs * (sampleRate / 1000);
  const float step = 6.2831853f * frequency / sampleRate;
  constexpr unsigned fadeFrames = sampleRate / 1000 * 2;
  int16_t data[chunkFrames * 2];
  for (unsigned start = 0; start < frames; start += chunkFrames) {
    const unsigned count = min(chunkFrames, frames - start);
    for (unsigned i = 0; i < count; ++i) {
      const unsigned frame = start + i;
      const float envelope = static_cast<float>(min(fadeFrames, min(frame, frames - 1 - frame))) / fadeFrames;
      const int16_t sample = amplitude * envelope * sinf(frame * step);
      data[i * 2] = data[i * 2 + 1] = sample;
    }
    size_t written;
    const size_t bytes = count * 2 * sizeof(int16_t);
    if (i2s_channel_write(audio, data, bytes, &written, 30) != ESP_OK || written != bytes) return false;
  }
  return true;
}

void playback(void *) {
  while (true) {
    Cue cue;
    if (xQueueReceive(cues, &cue, portMAX_DELAY) != pdTRUE) continue;
    bool played;
    if (cue == Cue::Error) {
      played = tone(560, 52, 8900) && tone(1, 23, 0) && tone(380, 78, 8900);
    } else {
      played = tone(2100, 10, 9500);
    }
    if (!played) Serial.println("Touch audio DMA write failed");
  }
}
}

void setupTouchSound() {
  i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  channel.dma_desc_num = 4;
  channel.dma_frame_num = chunkFrames;
  channel.auto_clear = true;
  if (i2s_new_channel(&channel, &audio, nullptr) != ESP_OK) return;
  i2s_std_config_t format{};
  format.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sampleRate);
  format.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
  format.gpio_cfg.mclk = I2S_GPIO_UNUSED;
  format.gpio_cfg.bclk = GPIO_NUM_24;
  format.gpio_cfg.ws = GPIO_NUM_25;
  format.gpio_cfg.dout = GPIO_NUM_26;
  format.gpio_cfg.din = I2S_GPIO_UNUSED;
  if (i2s_channel_init_std_mode(audio, &format) != ESP_OK ||
      i2s_channel_enable(audio) != ESP_OK) {
    i2s_del_channel(audio);
    audio = nullptr;
    return;
  }
  if (configureCodec()) {
    cues = xQueueCreate(1, sizeof(Cue));
    if (cues && Board_IO_SetOutput(BOARD_PA_CTRL_EXIO, true) &&
        xTaskCreate(playback, "touch-audio", 3072, nullptr, 1, nullptr) == pdPASS) {
      Serial.println("Touch audio ready: ES8311 / I2S");
      return;
    }
  }
  Board_IO_SetOutput(BOARD_PA_CTRL_EXIO, false);
  if (cues) vQueueDelete(cues);
  cues = nullptr;
  i2s_channel_disable(audio);
  i2s_del_channel(audio);
  audio = nullptr;
  Serial.println("Touch audio unavailable");
}

void requestTouchClick() {
  if (requested != Cue::Error) requested = Cue::Click;
}

void requestTouchError() { requested = Cue::Error; }

void serviceTouchSound() {
  if (cues && requested != Cue::None) xQueueOverwrite(cues, &requested);
  requested = Cue::None;
}
