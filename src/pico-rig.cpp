#include "pico/stdlib.h"
#include "pico/audio.h"
#include "pico/audio_i2s.h"
#include "tusb.h"
#include <cstdint>
#include <cstring>

#include "hardware/dma.h"
#include "audio/usb_audio.h"

namespace {
constexpr uint PIN_PTT_OPTO = 15; // Change to your optocoupler GPIO pin.
constexpr bool PTT_ACTIVE_HIGH = true;
constexpr uint8_t I2S_DATA_PIN = 21;
constexpr uint8_t I2S_CLOCK_PIN_BASE = 19;
constexpr uint8_t I2S_PIO_SM = 0;
constexpr uint32_t AUDIO_SAMPLE_RATE = 48000;
constexpr uint32_t AUDIO_MAX_SAMPLES_PER_USB_FRAME = AUDIO_SAMPLE_RATE / 1000 + 1;
volatile uint32_t audio_out_bytes_read_snapshot = 0;

audio_buffer_pool_t* init_audio_output() {
	static audio_format_t const audio_format{AUDIO_SAMPLE_RATE, AUDIO_BUFFER_FORMAT_PCM_S16, 1};
	static audio_buffer_format_t buffer_format{&audio_format, sizeof(int16_t)};
	int const dma_channel = dma_claim_unused_channel(false);
	if (dma_channel < 0)
		panic("No DMA channel available for I2S audio output");
	// audio_i2s_setup claims this channel during initialization.
	dma_channel_unclaim(static_cast<uint>(dma_channel));

	audio_i2s_config_t const i2s_config{
		I2S_DATA_PIN,
		I2S_CLOCK_PIN_BASE,
		static_cast<uint8_t>(dma_channel),
		I2S_PIO_SM,
	};

	audio_i2s_setup(&audio_format, &i2s_config);
	audio_buffer_pool_t* producer_pool = audio_new_producer_pool(&buffer_format, 4, AUDIO_MAX_SAMPLES_PER_USB_FRAME);
	if (producer_pool == nullptr || !audio_i2s_connect(producer_pool))
		panic("Failed to initialize I2S audio output");

	audio_i2s_set_enabled(true);
	return producer_pool;
}
} // namespace

extern "C" void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts) {
	(void)itf;
	(void)dtr;
	bool const active = PTT_ACTIVE_HIGH ? rts : !rts;
	gpio_put(PIN_PTT_OPTO, active);
}

int main() {
	stdio_init_all();

	gpio_init(PIN_PTT_OPTO);
	gpio_set_dir(PIN_PTT_OPTO, GPIO_OUT);
	gpio_put(PIN_PTT_OPTO, PTT_ACTIVE_HIGH ? false : true);

	audio_buffer_pool_t* audio_pool = init_audio_output();
	tusb_init();
	tud_disconnect();
	sleep_ms(100);
	tud_connect();

	while (true) {
		tud_task();
		audio_out_bytes_read_snapshot = usb_audio_out_bytes_read();

		while (usb_audio_out_streaming() && tud_audio_available() > 0) {
			audio_buffer_t* buffer = take_audio_buffer(audio_pool, false);
			if (buffer == nullptr)
				break;

			uint16_t const buffer_size = static_cast<uint16_t>(buffer->max_sample_count * buffer->format->sample_stride);
			uint16_t const bytes_read = usb_audio_read(buffer->buffer->bytes, buffer_size);
			if (bytes_read == 0) {
				release_audio_buffer(audio_pool, buffer);
				break;
			}

			if (usb_audio_out_muted())
				std::memset(buffer->buffer->bytes, 0, bytes_read);

			buffer->sample_count = static_cast<uint32_t>(bytes_read / buffer->format->sample_stride);
			give_audio_buffer(audio_pool, buffer);
		}
	}
}
