/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2023 Wim Taymans <wim.taymans@gmail.com> */
/* SPDX-License-Identifier: MIT */

#ifndef PIPEWIRE_RTP_STREAM_H
#define PIPEWIRE_RTP_STREAM_H

#ifdef __cplusplus
extern "C" {
#endif

struct rtp_stream;

#define DEFAULT_RAW_AUDIO_FORMAT  "S16BE"
#define DEFAULT_RAOP_AUDIO_FORMAT "S16LE"
#define DEFAULT_RATE		48000
#define DEFAULT_CHANNELS	2
#define DEFAULT_POSITION	"[ FL FR ]"
#define DEFAULT_LAYOUT		"Stereo"

#define ERROR_MSEC		2.0f
#define DEFAULT_SESS_LATENCY	100.0f

#define IP4_HEADER_SIZE		20
#define IP6_HEADER_SIZE		40
#define UDP_HEADER_SIZE		8
/* 12 bytes RTP header */
#define RTP_HEADER_SIZE		12

#define DEFAULT_MTU		1280
#define DEFAULT_MIN_PTIME	2.0f
#define DEFAULT_MAX_PTIME	20.0f

struct rtp_packet {
	struct spa_list link;

	void *data;
	size_t maxsize;
	size_t size;

	uint64_t nsec;
	uint16_t seq;
	uint32_t timestamp;
	size_t hlen;

	void *decoded;
	uint32_t decoded_len;
	uint32_t duration;

	void *tmp;
	size_t tmp_size;
};


struct rtp_stream_events {
#define RTP_VERSION_STREAM_EVENTS        0
	uint32_t version;

	void (*destroy) (void *data);

	void (*report_error) (void *data, const char *error);

	/* Requests the network connection to be opened. If result is non-NULL,
	 * the call sets it to >0 in case of success, and a negative errno error
	 * code in case of failure. (Result value 0 is unused.) */
	void (*open_connection) (void *data, int *result);

	/* Requests the network connection to be closed. If result is non-NULL,
	 * the call sets it to >0 in case of success, 0 if the connection was
	 * already closed, and a negative errno error code in case of failure. */
	void (*close_connection) (void *data, int *result);

	void (*param_changed) (void *data, uint32_t id, const struct spa_pod *param);

	void (*command) (void *data, const struct spa_command *command);

	void (*send_packet) (void *data, struct rtp_packet *packet);

	void (*send_feedback) (void *data, uint32_t seqnum);
};

struct rtp_stream *rtp_stream_new(struct pw_core *core,
		enum pw_direction direction, struct pw_properties *props,
		const struct rtp_stream_events *events, void *data);

void rtp_stream_destroy(struct rtp_stream *s);
/* Start the RTP stream and open its connection from the main loop. */
int rtp_stream_start(struct rtp_stream *s);
/* Call on the RTP data loop or while holding its lock. */
void rtp_stream_reset_receiver(struct rtp_stream *s);

int rtp_stream_update_properties(struct rtp_stream *s, const struct spa_dict *dict);

struct rtp_packet *rtp_stream_get_free_packet(struct rtp_stream *s);
struct rtp_packet *rtp_stream_peek_pending_packet(struct rtp_stream *s);
void rtp_stream_clear_pending_packet(struct rtp_stream *s);
void rtp_stream_clear_queued_packets(struct rtp_stream *s);


int rtp_stream_receive_packet(struct rtp_stream *s, struct rtp_packet *p,
				uint64_t current_time);

void rtp_stream_queue_packet(struct rtp_stream *s, struct rtp_packet *p);
void rtp_stream_dequeue_packet(struct rtp_stream *s, struct rtp_packet *p);
void rtp_stream_queue_iov(struct rtp_stream *s, struct iovec *iov, int n_iov);

void rtp_stream_send_packet(struct rtp_stream *s, struct rtp_packet *p);
int rtp_stream_resend_packets(struct rtp_stream *s, uint16_t seq, uint16_t num);

uint64_t rtp_stream_get_nsec(struct rtp_stream *s);

uint64_t rtp_stream_get_time(struct rtp_stream *s, uint32_t *rate);

uint16_t rtp_stream_get_seq(struct rtp_stream *s);

size_t rtp_stream_get_mtu(struct rtp_stream *s);

void rtp_stream_set_first(struct rtp_stream *s);

int rtp_stream_set_active(struct rtp_stream *s, bool active);
void rtp_stream_set_error(struct rtp_stream *s, int res, const char *error);
enum pw_stream_state rtp_stream_get_state(struct rtp_stream *s, const char **error);

int rtp_stream_set_param(struct rtp_stream *s, uint32_t id, const struct spa_pod *param);

int rtp_stream_update_params(struct rtp_stream *stream,
			const struct spa_pod **params,
			uint32_t n_params);

void rtp_stream_update_process_latency(struct rtp_stream *stream,
				const struct spa_process_latency_info *process_latency);

int rtp_stream_run_in_data_loop(struct rtp_stream *s, spa_invoke_func_t func,
				uint32_t seq, const void *data, size_t size, void *user_data);

#ifdef __cplusplus
}
#endif

#endif /* PIPEWIRE_RTP_STREAM_H */
