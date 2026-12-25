/*
 * Sound of the phone to the radio's mixer, and its microphone to the phone.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "aa.h"

void sound_start(int ch) { (void)ch; }
void sound_data(int ch, const uint8_t *data, int size) { (void)data; (void)size; session_ack(ch); }
void sound_stop(int ch) { (void)ch; }
void mic_open(bool on) { (void)on; }
