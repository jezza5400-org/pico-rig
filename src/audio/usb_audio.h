#pragma once

#include <cstdint>

bool usb_audio_in_streaming();
bool usb_audio_out_streaming();

bool usb_audio_in_muted();
bool usb_audio_out_muted();

uint16_t usb_audio_read(void* buffer, uint16_t buffer_size);
uint32_t usb_audio_out_bytes_read();

uint16_t usb_audio_write(const void* buffer, uint16_t buffer_size);
