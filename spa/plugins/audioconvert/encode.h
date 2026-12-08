/* Spa */
/* SPDX-FileCopyrightText: Copyright © 2026 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#include <string.h>
#include <stdio.h>

#include <spa/utils/defs.h>

struct encoder {
	uint32_t cpu_flags;
	uint32_t func_cpu_flags;
	const char *func_name;

	struct spa_log *log;

	uint32_t flags;
#define ENCODER_CODEC_NONE	0
#define ENCODER_CODEC_AC3	1
#define ENCODER_CODEC_DTS	2
	uint32_t codec;
	uint32_t rate;
	uint32_t n_channels;
	uint32_t bit_rate;		/* 0 for the codec's default */

	int (*process) (struct encoder *enc, void *dst, const float * SPA_RESTRICT src[],
			uint32_t n_samples);
	void (*free) (struct encoder *enc);

	void *data;
};

bool encoder_enabled(uint32_t codec);
int encoder_init(struct encoder *enc);

uint32_t encoder_recalc_latency(struct encoder *enc, uint32_t in_samples, bool adjust);

#define encoder_process(enc,...)	(enc)->process(enc, __VA_ARGS__)
#define encoder_free(enc)		(enc)->free(enc)
