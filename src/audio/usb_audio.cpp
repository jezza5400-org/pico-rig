#include "class/audio/audio.h"
#include "tusb.h"

#include <algorithm>
#include <array>
#include <cstdint>

#ifndef ITF_NUM_AUDIO_CONTROL
#define ITF_NUM_AUDIO_CONTROL 2
#endif

#ifndef ITF_NUM_AUDIO_STREAMING_OUT
#define ITF_NUM_AUDIO_STREAMING_OUT 3
#endif

#ifndef ITF_NUM_AUDIO_STREAMING_IN
#define ITF_NUM_AUDIO_STREAMING_IN 4
#endif

static constexpr uint8_t AUDIO_ENTITY_MIC_INPUT = 1;
static constexpr uint8_t AUDIO_ENTITY_MIC_FEATURE = 2;
static constexpr uint8_t AUDIO_ENTITY_MIC_OUTPUT = 3;

static constexpr uint8_t AUDIO_ENTITY_SPK_INPUT = 4;
static constexpr uint8_t AUDIO_ENTITY_SPK_FEATURE = 5;
static constexpr uint8_t AUDIO_ENTITY_SPK_OUTPUT = 6;

static constexpr uint8_t AUDIO_EP_OUT = 0x03;
static constexpr uint8_t AUDIO_EP_IN = 0x83;

static constexpr uint32_t AUDIO_SAMPLE_RATE = 48000;
static constexpr uint8_t AUDIO_CHANNELS = 1;
static constexpr uint8_t AUDIO_BITS = 16;
static constexpr uint16_t AUDIO_BYTES_PER_FRAME = (AUDIO_SAMPLE_RATE / 1000) * AUDIO_CHANNELS * (AUDIO_BITS / 8);

static constexpr int16_t AUDIO_VOLUME_MIN = -15360; // -60 dB
static constexpr int16_t AUDIO_VOLUME_MAX = 0;      //   0 dB
static constexpr int16_t AUDIO_VOLUME_RES = 256;    //   1 dB

static bool audio_in_streaming = false;
static bool audio_out_streaming = false;
static bool audio_in_mute = false;
static bool audio_out_mute = false;
static int16_t audio_in_volume = 0;
static int16_t audio_out_volume = 0;
static uint32_t audio_in_rate = AUDIO_SAMPLE_RATE;
static uint32_t audio_out_rate = AUDIO_SAMPLE_RATE;
static uint32_t audio_out_bytes_read = 0;

static std::array<uint8_t, 3> audio_control_response{};

bool usb_audio_in_streaming() {
	return audio_in_streaming;
}
bool usb_audio_out_streaming() {
	return audio_out_streaming;
}
bool usb_audio_in_muted() {
	return audio_in_mute;
}
bool usb_audio_out_muted() {
	return audio_out_mute;
}
int16_t usb_audio_in_volume() {
	return audio_in_volume;
}
int16_t usb_audio_out_volume() {
	return audio_out_volume;
}
uint16_t usb_audio_bytes_per_frame() {
	return AUDIO_BYTES_PER_FRAME;
}

bool tud_audio_get_req_entity_cb(uint8_t rhport, tusb_control_request_t const* request) {
	uint8_t const entity_id = static_cast<uint8_t>(request->wIndex >> 8);
	uint8_t const control = static_cast<uint8_t>(request->wValue >> 8);
	uint8_t const channel = static_cast<uint8_t>(request->wValue & 0xff);

	if (channel != 0)
		return false;

	if (control == AUDIO10_FU_CTRL_MUTE) {
		uint8_t value = 0;
		if (entity_id == AUDIO_ENTITY_MIC_FEATURE)
			value = audio_in_mute ? 1 : 0;
		else if (entity_id == AUDIO_ENTITY_SPK_FEATURE)
			value = audio_out_mute ? 1 : 0;
		else
			return false;
		audio_control_response[0] = value;
		return tud_control_xfer(rhport, request, audio_control_response.data(), sizeof(value));
	}

	if (control == AUDIO10_FU_CTRL_VOLUME) {
		int16_t value = 0;
		switch (request->bRequest) {
		case AUDIO10_CS_REQ_GET_CUR:
			if (entity_id == AUDIO_ENTITY_MIC_FEATURE)
				value = audio_in_volume;
			else if (entity_id == AUDIO_ENTITY_SPK_FEATURE)
				value = audio_out_volume;
			else
				return false;
			break;
		case AUDIO10_CS_REQ_GET_MIN:
			value = AUDIO_VOLUME_MIN;
			break;
		case AUDIO10_CS_REQ_GET_MAX:
			value = AUDIO_VOLUME_MAX;
			break;
		case AUDIO10_CS_REQ_GET_RES:
			value = AUDIO_VOLUME_RES;
			break;
		default:
			return false;
		}
		uint16_t const encoded_value = static_cast<uint16_t>(value);
		audio_control_response[0] = static_cast<uint8_t>(encoded_value & 0xff);
		audio_control_response[1] = static_cast<uint8_t>(encoded_value >> 8);
		return tud_control_xfer(rhport, request, audio_control_response.data(), sizeof(value));
	}

	return false;
}

bool tud_audio_set_req_entity_cb(uint8_t rhport, tusb_control_request_t const* request, uint8_t* buffer) {
	(void)rhport;
	uint8_t const entity_id = static_cast<uint8_t>(request->wIndex >> 8);
	uint8_t const control = static_cast<uint8_t>(request->wValue >> 8);
	uint8_t const channel = static_cast<uint8_t>(request->wValue & 0xff);

	if (channel != 0 || request->bRequest != AUDIO10_CS_REQ_SET_CUR)
		return false;

	if (control == AUDIO10_FU_CTRL_MUTE) {
		if (request->wLength != 1)
			return false;
		bool const mute = buffer[0] != 0;
		if (entity_id == AUDIO_ENTITY_MIC_FEATURE)
			audio_in_mute = mute;
		else if (entity_id == AUDIO_ENTITY_SPK_FEATURE)
			audio_out_mute = mute;
		else
			return false;
		return true;
	}

	if (control == AUDIO10_FU_CTRL_VOLUME) {
		if (request->wLength != 2)
			return false;
		int16_t vol = static_cast<int16_t>(static_cast<uint16_t>(buffer[0]) | (static_cast<uint16_t>(buffer[1]) << 8));
		vol = std::clamp(vol, AUDIO_VOLUME_MIN, AUDIO_VOLUME_MAX);
		if (entity_id == AUDIO_ENTITY_MIC_FEATURE)
			audio_in_volume = vol;
		else if (entity_id == AUDIO_ENTITY_SPK_FEATURE)
			audio_out_volume = vol;
		else
			return false;
		return true;
	}

	return false;
}

bool tud_audio_get_req_ep_cb(uint8_t rhport, tusb_control_request_t const* request) {
	if (static_cast<uint8_t>(request->wValue >> 8) != 0x01)
		return false;
	uint8_t const ep = static_cast<uint8_t>(request->wIndex & 0xff);

	uint32_t rate = 0;
	if (ep == AUDIO_EP_OUT)
		rate = audio_out_rate;
	else if (ep == AUDIO_EP_IN)
		rate = audio_in_rate;
	else
		return false;

	audio_control_response[0] = static_cast<uint8_t>(rate & 0xff);
	audio_control_response[1] = static_cast<uint8_t>((rate >> 8) & 0xff);
	audio_control_response[2] = static_cast<uint8_t>((rate >> 16) & 0xff);
	return tud_control_xfer(rhport, request, audio_control_response.data(), 3);
}

bool tud_audio_set_req_ep_cb(uint8_t rhport, tusb_control_request_t const* request, uint8_t* buffer) {
	(void)rhport;
	if (static_cast<uint8_t>(request->wValue >> 8) != 0x01)
		return false;
	if (request->bRequest != AUDIO10_CS_REQ_SET_CUR || request->wLength != 3)
		return false;

	uint32_t const rate = static_cast<uint32_t>(buffer[0]) | (static_cast<uint32_t>(buffer[1]) << 8) | (static_cast<uint32_t>(buffer[2]) << 16);
	if (rate != AUDIO_SAMPLE_RATE)
		return false;

	uint8_t const ep = static_cast<uint8_t>(request->wIndex & 0xff);
	if (ep == AUDIO_EP_OUT)
		audio_out_rate = rate;
	else if (ep == AUDIO_EP_IN)
		audio_in_rate = rate;
	else
		return false;
	return true;
}

bool tud_audio_set_itf_cb(uint8_t rhport, tusb_control_request_t const* request) {
	(void)rhport;
	uint8_t const itf = static_cast<uint8_t>(request->wIndex & 0xff);
	uint8_t const alt = static_cast<uint8_t>(request->wValue & 0xff);

	if (itf == ITF_NUM_AUDIO_STREAMING_OUT) {
		audio_out_streaming = (alt != 0);
		return true;
	}
	if (itf == ITF_NUM_AUDIO_STREAMING_IN) {
		audio_in_streaming = (alt != 0);
		return true;
	}
	return false;
}

uint16_t usb_audio_read(void* buffer, uint16_t buffer_size) {
	if (!audio_out_streaming)
		return 0;
	uint16_t const bytes_read = tud_audio_read(buffer, buffer_size);
	audio_out_bytes_read += bytes_read;
	return bytes_read;
}

uint32_t usb_audio_out_bytes_read() {
	return audio_out_bytes_read;
}

uint16_t usb_audio_write(void const* buffer, uint16_t buffer_size) {
	if (!audio_in_streaming || audio_in_mute)
		return 0;
	return tud_audio_write(buffer, buffer_size);
}
