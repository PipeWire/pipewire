/* Simple Plugin API */
/* SPDX-FileCopyrightText: Copyright © 2026 Arun Raghavan */
/* SPDX-License-Identifier: MIT */

#ifndef SPA_AUDIO_VOLUME_H
#define SPA_AUDIO_VOLUME_H

#ifdef __cplusplus
extern "C" {
#endif

/** Flags for volume control capabilities */
enum spa_audio_volume_control_flags {
	SPA_AUDIO_VOLUME_CONTROL_NONE = 0,				/**<< No flags */
	SPA_AUDIO_VOLUME_CONTROL_READ_VOLUME = (1 << 0),		/**<< Volume value can be read */
	SPA_AUDIO_VOLUME_CONTROL_WRITE_VOLUME_VALUE = (1 << 1),		/**<< Volume value can be set */
	SPA_AUDIO_VOLUME_CONTROL_WRITE_VOLUME_UPDOWN = (1 << 2),	/**<< Volume value can incremented/decremented */
	SPA_AUDIO_VOLUME_CONTROL_READ_MUTE = (1 << 3),			/**<< Mute state can be read */
	SPA_AUDIO_VOLUME_CONTROL_WRITE_MUTE_VALUE = (1 << 4),		/**<< Mute state can be set */
	SPA_AUDIO_VOLUME_CONTROL_WRITE_MUTE_TOGGLE = (1 << 5),		/**<< Mute state can be toggled */
	SPA_AUDIO_VOLUME_CONTROL_READ_BALANCE = (1 << 6),		/**<< Per-channel volumes can be read */
	SPA_AUDIO_VOLUME_CONTROL_WRITE_BALANCE = (1 << 7),		/**<< Per-channel volumes can be set */
};

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SPA_AUDIO_VOLUME_H */
