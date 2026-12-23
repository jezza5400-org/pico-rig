#include "pico/stdlib.h"
#include "pico/audio.h"
#include "pico/audio_i2s.h"
#include "pico/cyw43_arch.h"
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "tusb.h"

#include "audio/usb_audio.h"
#include "i2s.pio.h"

#include <boards/pico2_w.h>
#include <cyw43.h>
#include <hardware/gpio.h>

#include <array>
#include <cstdint>
#include <cstring>

namespace {
constexpr uint PIN_PTT_OPTO = 15;
constexpr bool PTT_ACTIVE_HIGH = true;

constexpr uint8_t DAC_DATA_PIN = 21;
constexpr uint8_t DAC_CLOCK_PIN_BASE = 19;
constexpr uint8_t DAC_PIO_SM = 0;

PIO const PCM1808_PIO = pio1;
constexpr uint8_t PCM1808_MCLK_PIN = 10;
constexpr uint8_t PCM1808_BCK_PIN = 11;
constexpr uint8_t PCM1808_LRCK_PIN = 12;
constexpr uint8_t PCM1808_DOUT_PIN = 13;
constexpr uint8_t PCM1808_MCLK_SM = 0;
constexpr uint8_t PCM1808_RX_SM = 1;

constexpr uint32_t AUDIO_SAMPLE_RATE = 48000;
static_assert(PCM1808_LRCK_PIN == PCM1808_BCK_PIN + 1);
constexpr uint32_t AUDIO_MAX_SAMPLES_PER_USB_FRAME = (AUDIO_SAMPLE_RATE / 1000) + 1;
constexpr std::size_t PCM1808_DMA_RING_WORDS = 1024;
constexpr std::size_t PCM1808_DMA_RING_BYTES = PCM1808_DMA_RING_WORDS * sizeof(uint32_t);
constexpr std::size_t USB_CAPTURE_FRAME_BYTES = 2 * sizeof(int16_t);
constexpr std::size_t USB_CAPTURE_BUFFER_BYTES = AUDIO_MAX_SAMPLES_PER_USB_FRAME * USB_CAPTURE_FRAME_BYTES;

alignas(PCM1808_DMA_RING_BYTES) std::array<uint32_t, PCM1808_DMA_RING_WORDS> pcm1808_dma_ring{};
uint pcm1808_dma_channel = 0;
uint32_t pcm1808_dma_cursor = 0;
std::array<uint8_t, USB_CAPTURE_BUFFER_BYTES> usb_capture_pending{};
std::size_t usb_capture_pending_bytes = 0;
volatile uint32_t audio_out_bytes_read_snapshot = 0;

audio_buffer_pool_t* init_audio_output() {
	constexpr audio_format_t audio_format{
		.sample_freq = AUDIO_SAMPLE_RATE,
		.format = AUDIO_BUFFER_FORMAT_PCM_S16,
		.channel_count = 2,
	};
	static audio_buffer_format_t buffer_format{
		.format = &audio_format,
		.sample_stride = 2 * sizeof(int16_t),
	};

	int const dma_channel = dma_claim_unused_channel(false);
	if (dma_channel < 0) panic("No DMA channel available for I2S audio output");
	dma_channel_unclaim(static_cast<uint>(dma_channel));

	audio_i2s_config_t const i2s_config{
		.data_pin = DAC_DATA_PIN,
		.clock_pin_base = DAC_CLOCK_PIN_BASE,
		.dma_channel = static_cast<uint8_t>(dma_channel),
		.pio_sm = DAC_PIO_SM,
	};

	audio_i2s_setup(&audio_format, &i2s_config);
	audio_buffer_pool_t* producer_pool =
		audio_new_producer_pool(&buffer_format, 4, AUDIO_MAX_SAMPLES_PER_USB_FRAME);
	if (producer_pool == nullptr || !audio_i2s_connect(producer_pool))
		panic("Failed to initialize I2S audio output");

	audio_i2s_set_enabled(true);
	return producer_pool;
}

void __isr pcm1808_dma_irq_handler() {
	if (!dma_irqn_get_channel_status(1, pcm1808_dma_channel)) return;

	dma_irqn_acknowledge_channel(1, pcm1808_dma_channel);
	dma_channel_set_trans_count(pcm1808_dma_channel, PCM1808_DMA_RING_WORDS, true);
}

void init_pcm1808_input() {
	constexpr uint32_t pcm1808_scki_hz = AUDIO_SAMPLE_RATE * 256;
	constexpr uint32_t rx_instruction_hz = AUDIO_SAMPLE_RATE * 128;
	constexpr uint32_t mclk_instruction_hz = pcm1808_scki_hz * 2;

	uint const mclk_offset = pio_add_program(PCM1808_PIO, &pcm1808_mclk_program);
	uint const rx_offset = pio_add_program(PCM1808_PIO, &pcm1808_rx_program);
	float const sys_hz = static_cast<float>(clock_get_hz(clk_sys));

	pcm1808_mclk_program_init(
		PCM1808_PIO,
		PCM1808_MCLK_SM,
		mclk_offset,
		PCM1808_MCLK_PIN,
		sys_hz / static_cast<float>(mclk_instruction_hz)
	);
	pcm1808_rx_program_init(
		PCM1808_PIO,
		PCM1808_RX_SM,
		rx_offset,
		PCM1808_BCK_PIN,
		PCM1808_LRCK_PIN,
		PCM1808_DOUT_PIN,
		sys_hz / static_cast<float>(rx_instruction_hz)
	);

	pio_sm_set_enabled(PCM1808_PIO, PCM1808_MCLK_SM, false);
	pio_sm_set_enabled(PCM1808_PIO, PCM1808_RX_SM, false);

	pcm1808_dma_channel = dma_claim_unused_channel(true);
	dma_channel_config dma_config = dma_channel_get_default_config(pcm1808_dma_channel);
	channel_config_set_dreq(&dma_config, pio_get_dreq(PCM1808_PIO, PCM1808_RX_SM, false));
	channel_config_set_read_increment(&dma_config, false);
	channel_config_set_write_increment(&dma_config, true);
	channel_config_set_ring(&dma_config, true, 12);
	dma_channel_configure(
		pcm1808_dma_channel,
		&dma_config,
		pcm1808_dma_ring.data(),
		&PCM1808_PIO->rxf[PCM1808_RX_SM],
		PCM1808_DMA_RING_WORDS,
		false
	);

	dma_channel_set_irq1_enabled(pcm1808_dma_channel, true);
	irq_add_shared_handler(
		DMA_IRQ_1,
		pcm1808_dma_irq_handler,
		PICO_SHARED_IRQ_HANDLER_DEFAULT_ORDER_PRIORITY
	);
	irq_set_enabled(DMA_IRQ_1, true);
	dma_start_channel_mask(1U << pcm1808_dma_channel);

	pio_enable_sm_mask_in_sync(PCM1808_PIO, (1U << PCM1808_MCLK_SM) | (1U << PCM1808_RX_SM));
}

void service_audio_output(audio_buffer_pool_t* audio_pool) {
	audio_out_bytes_read_snapshot = usb_audio_out_bytes_read();

	while (usb_audio_out_streaming() && tud_audio_available() > 0) {
		audio_buffer_t* buffer = take_audio_buffer(audio_pool, false);
		if (buffer == nullptr) break;

		uint16_t const buffer_size =
			static_cast<uint16_t>(buffer->max_sample_count * buffer->format->sample_stride);
		uint16_t const bytes_read = usb_audio_read(buffer->buffer->bytes, buffer_size);
		if (bytes_read == 0) {
			release_audio_buffer(audio_pool, buffer);
			break;
		}

		if (usb_audio_out_muted()) std::memset(buffer->buffer->bytes, 0, bytes_read);

		buffer->sample_count =
			static_cast<uint32_t>(bytes_read / buffer->format->sample_stride);
		give_audio_buffer(audio_pool, buffer);
	}
}

void flush_usb_capture_pending() {
	if (usb_capture_pending_bytes == 0) return;

	uint16_t const bytes_written = usb_audio_write(
		usb_capture_pending.data(),
		static_cast<uint16_t>(usb_capture_pending_bytes)
	);
	if (bytes_written == 0) return;

	usb_capture_pending_bytes -= bytes_written;
	std::memmove(
		usb_capture_pending.data(),
		usb_capture_pending.data() + bytes_written,
		usb_capture_pending_bytes
	);
}

void service_pcm1808_input() {
	uint32_t const write_address = dma_channel_hw_addr(pcm1808_dma_channel)->write_addr;
	uint32_t const ring_base = static_cast<uint32_t>(
		reinterpret_cast<uintptr_t>(pcm1808_dma_ring.data())
	);
	uint32_t const write_index =
		((write_address - ring_base) / sizeof(uint32_t)) & (PCM1808_DMA_RING_WORDS - 1);
	uint32_t available = (write_index - pcm1808_dma_cursor) & (PCM1808_DMA_RING_WORDS - 1);

	if (!usb_audio_in_streaming() || usb_audio_in_muted()) {
		usb_capture_pending_bytes = 0;
		uint32_t const frames_to_drop = available / 2;
		pcm1808_dma_cursor =
			(pcm1808_dma_cursor + (frames_to_drop * 2)) & (PCM1808_DMA_RING_WORDS - 1);
		return;
	}

	flush_usb_capture_pending();
	while (available >= 2 &&
		   usb_capture_pending_bytes + USB_CAPTURE_FRAME_BYTES <= usb_capture_pending.size()) {
		uint32_t const left_word = pcm1808_dma_ring[pcm1808_dma_cursor];
		uint32_t const right_word =
			pcm1808_dma_ring[(pcm1808_dma_cursor + 1) & (PCM1808_DMA_RING_WORDS - 1)];
		int16_t const left = static_cast<int16_t>(left_word >> 15);
		int16_t const right = static_cast<int16_t>(right_word >> 15);

		std::memcpy(usb_capture_pending.data() + usb_capture_pending_bytes, &left, sizeof(left));
		std::memcpy(
			usb_capture_pending.data() + usb_capture_pending_bytes + sizeof(left),
			&right,
			sizeof(right)
		);
		usb_capture_pending_bytes += USB_CAPTURE_FRAME_BYTES;
		pcm1808_dma_cursor =
			(pcm1808_dma_cursor + 2) & (PCM1808_DMA_RING_WORDS - 1);
		available -= 2;
	}
	flush_usb_capture_pending();
}
} // namespace

extern "C" void tud_cdc_line_state_cb(
	[[maybe_unused]] uint8_t itf,
	[[maybe_unused]] bool dtr,
	bool rts
) {
	bool const active = PTT_ACTIVE_HIGH ? rts : !rts;
	cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, active);
	gpio_put(PIN_PTT_OPTO, active);
}

int main() {
	if (!set_sys_clock_khz(153600, true)) panic("Failed to set the 153.6 MHz system clock");
	stdio_init_all();

	if (cyw43_arch_init() != 0) return -1;

	gpio_init(PIN_PTT_OPTO);
	gpio_set_dir(PIN_PTT_OPTO, GPIO_OUT);
	gpio_put(PIN_PTT_OPTO, !PTT_ACTIVE_HIGH);

	audio_buffer_pool_t* audio_pool = init_audio_output();
	init_pcm1808_input();

	tusb_init();
	tud_disconnect();
	sleep_ms(100);
	tud_connect();

	while (true) {
		tud_task();
		service_audio_output(audio_pool);
		service_pcm1808_input();
	}
}
