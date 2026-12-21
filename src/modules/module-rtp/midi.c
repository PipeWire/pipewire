/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2022 Wim Taymans <wim.taymans@gmail.com> */
/* SPDX-License-Identifier: MIT */

#include <inttypes.h>
#include <limits.h>

static int parse_journal(struct rtp_stream *impl, uint8_t *packet, uint16_t seq, uint32_t len)
{
	struct rtp_midi_journal *j;

	if (len < sizeof(*j))
		return -EINVAL;
	j = (struct rtp_midi_journal*)packet;
	uint16_t seqnum = ntohs(j->checkpoint_seqnum);
	rtp_stream_call_send_feedback(impl, seqnum);
	return 0;
}

static int parse_varlen(uint8_t *p, uint32_t avail, uint32_t *result)
{
	uint32_t value = 0, offs = 0;
	while (offs < avail) {
		uint8_t b = p[offs++];
		if (value > (UINT32_MAX >> 7))
			return -ERANGE;
		value = (value << 7) | (b & 0x7f);
		if ((b & 0x80) == 0) {
			*result = value;
			return offs;
		}
	}
	return -EINVAL;
}

/* The size of the MIDI command at p, as RTP-MIDI carries it (RFC 6295 3):
 * plain MIDI 1.0 bytes, nothing length-prefixed as in a MIDI file. */
static int get_midi_size(uint8_t *p, uint32_t avail)
{
	int size;
	uint32_t offs = 0;

	if (avail < 1)
		return -EINVAL;
	switch (p[offs++]) {
	case 0xc0 ... 0xdf:
		size = 2;
		break;
	case 0x80 ... 0xbf:
	case 0xe0 ... 0xef:
		size = 3;
		break;
	case 0xf0:
	case 0xf7:
		/* SysEx, whole or a segment (a continuing one starts with F7): up to
		 * and including the next F7 (its end), F0 (more segments follow) or
		 * F4 (cancelled) */
		for (; offs < avail; offs++) {
			if (p[offs] == 0xf0 || p[offs] == 0xf7 || p[offs] == 0xf4)
				return offs + 1;
		}
		return -EINVAL;
	case 0xf1:
	case 0xf3:
		size = 2;
		break;
	case 0xf2:
		size = 3;
		break;
	case 0xf6:
	case 0xf8 ... 0xff:
		/* tune request, real-time (clock, start, stop, ...), reset */
		size = 1;
		break;
	default:
		return -EINVAL;
	}
	return size;
}

/* read events beteen begin and end timestamp. */
static void midi_packet_buffer_read(struct rtp_stream *impl, uint32_t timestamp, uint32_t duration,
		uint32_t rate, uint64_t nsec, struct spa_pod_builder *b)
{
	struct rtp_packet *p, *t;
	struct spa_pod_frame f[1];
	uint32_t ts_begin = SPA_SCALE32(timestamp, impl->rate, rate);
	uint32_t ts_end = SPA_SCALE32(timestamp + duration, impl->rate, rate);

	spa_pod_builder_push_sequence(b, &f[0], 0);

	spa_list_for_each_safe(p, t, &impl->queued, link) {
		uint32_t ts;
		uint32_t offs, plen, len, end;
		uint64_t base;
		uint8_t *packet;
		bool first = true;
		struct rtp_midi_header hdr;

		if (p->decoded == NULL) {
			uint32_t t, d;

			offs = p->hlen;
			packet = p->data;
			plen = p->size;

			if (!impl->direct_timestamp) {
				/* calculate the stream position when the packet was captured */
				t = SPA_SCALE32(timestamp, impl->rate, rate) -
					(nsec - p->nsec) * impl->rate / SPA_NSEC_PER_SEC;
				/* make diff with rtp timestamp */
				d = p->timestamp - t;

				/* smooth outh the delay */
				if (impl->delay == 0)
					impl->delay = d;
				else
					impl->delay = (31 * (uint64_t)impl->delay + d) / 32;

				pw_log_trace_fp("%u %u %u %u %u %u", p->seq, t, d,
						impl->delay, p->timestamp, p->timestamp - impl->delay);

				/* our new timestamp is mapped to stream time with the extra
				 * delay added */
				p->timestamp = p->timestamp - impl->delay + impl->target_buffer;
			}

			SPA_STATIC_ASSERT(sizeof hdr == 2);
			memcpy(&hdr, &packet[offs++], 1);
			if (hdr.b) {
				if (offs >= plen) {
					pw_log_warn("invalid packet: no room for long length byte");
					continue;
				}
				hdr.len_b = packet[offs++];
				len = (hdr.len << 8) | hdr.len_b;
			} else {
				hdr.len_b = 0;
				len = hdr.len;
			}
			if (plen - offs < len) {
				pw_log_warn("invalid packet %" PRIu64 " > %" PRIu32, (uint64_t)offs + len, plen);
				continue;
			}
			end = len + offs;
			if (hdr.j)
				parse_journal(impl, &packet[end], p->seq, plen - end);

			p->decoded = SPA_PTROFF(p->data, offs, void);
			p->decoded_len = len;
		}

		/* bring packet time to graph time */
		base = (uint64_t)p->timestamp;
		if (base >= ts_end)
			break;

		memcpy(&hdr, p->data, 1);
		packet = p->decoded;
		end = p->decoded_len;
		offs = 0;

		while (offs < end) {
			uint32_t delta;
			int size, tail_trim = 0;

			if (first && !hdr.z)
				delta = 0;
			else {
				size = parse_varlen(&packet[offs], end - offs, &delta);
				if (size < 0) {
					pw_log_warn("invalid offset at offset %u/%u (%d): %s",
							offs, end, size, spa_strerror(size));
					spa_debug_mem(0, p->data, p->size);
					break;
				}
				offs += size;
			}
			//base += (uint32_t)(delta * impl->corr);
			base += delta;

			size = get_midi_size(&packet[offs], end - offs);
			if (size <= 0 || (unsigned int)size > end - offs) {
				pw_log_warn("invalid size (%08x) %d (%u %u)",
						packet[offs], size, offs, end);
				spa_debug_mem(0, p->data, p->size);
				break;
			}
			if (base >= ts_begin) {
				if (base >= ts_end)
					goto done;

				if ((packet[offs] == 0xf0 || packet[offs] == 0xf7) &&
				    packet[offs + size-1] == 0xf0)
					tail_trim++;

				ts = SPA_SCALE32(base - ts_begin, impl->rate, rate);
				ts = SPA_CLAMP(ts, 0u, duration);

				spa_pod_builder_control(b, ts, SPA_CONTROL_Midi);
				spa_pod_builder_bytes(b, &packet[offs], size - tail_trim);
			}
			offs += size;
			first = false;
		}
	}
done:
	if (spa_pod_builder_pop(b, &f[0]) == NULL)
		pw_log_warn("overflow");
}


/* TODO: Direct timestamp mode here may require a rework. See audio.c for a reference.
 * Also check out the usage of actual_max_buffer_size in audio.c. */

static void rtp_midi_process_playback(void *data)
{
	struct rtp_stream *impl = data;
	struct pw_buffer *buf;
	struct spa_data *d;
	uint32_t timestamp, duration, maxsize, rate;
	struct spa_pod_builder b;
	uint64_t nsec;

	if ((buf = pw_stream_dequeue_buffer(impl->stream)) == NULL) {
		pw_log_info("Out of stream buffers: %m");
		return;
	}
	d = buf->buffer->datas;

	maxsize = d[0].maxsize;

	/* we always use the graph position to select events, the receiver side is
	 * responsible for smoothing out the RTP timestamps to graph time */
	if (impl->io_position) {
		duration = impl->io_position->clock.duration;
		timestamp = impl->io_position->clock.position;
		rate = impl->io_position->clock.rate.denom;
		nsec = impl->io_position->clock.nsec;
	} else {
		duration = 8192;
		timestamp = 0;
		rate = impl->rate;
		nsec = 0;
	}

	/* we copy events into the buffer based on the rtp timestamp + delay. */
	spa_pod_builder_init(&b, d[0].data, maxsize);

	midi_packet_buffer_read(impl, timestamp, duration, rate, nsec, &b);

	if (b.state.offset > maxsize) {
		pw_log_warn("overflow buffer %u %u", b.state.offset, maxsize);
		b.state.offset = 0;
	}
	d[0].chunk->offset = 0;
	d[0].chunk->size = b.state.offset;
	d[0].chunk->stride = 1;
	d[0].chunk->flags = 0;

	pw_stream_queue_buffer(impl->stream, buf);
}

static int write_event(uint8_t *p, uint32_t buffer_size, uint32_t delta, const uint8_t *ev, uint32_t size)
{
	uint64_t buffer;
	uint8_t b;
	unsigned int count = 0;
	uint32_t total;

	total = size;
	if ((ev[0] == 0xf0 || ev[0] == 0xf7) && ev[size-1] != 0xf7)
		total++;

	if (buffer_size <= total)
		return -ENOSPC;
	buffer = delta & 0x7f;
	while ((delta >>= 7)) {
		if (buffer > (UINT64_MAX >> 8))
			return -ERANGE;
		buffer <<= 8;
		buffer |= ((delta & 0x7f) | 0x80);
	}
	do  {
		if (count >= buffer_size)
			return -ENOSPC;
		b = buffer & 0xff;
		p[count++] = b;
		buffer >>= 8;
	} while (b & 0x80);

	if (buffer_size - total < count ||
	    count + total > (unsigned int)INT_MAX)
		return -ENOSPC;
	memcpy(&p[count], ev, size);
	if (size < total)
		p[count+size] = 0xf0;
	return (int)(count + total);
}

static void rtp_midi_queue_packets(struct rtp_stream *impl,
		struct spa_pod_parser *parser, uint32_t timestamp, uint32_t rate)
{
	struct spa_pod_control c;
	const void *c_body;
	struct rtp_header header;
	struct rtp_midi_header midi_header;
	struct iovec iov[3];
	uint32_t len, prev_offset, base, max_size;
	uint8_t buffer[impl->payload_size];

	spa_zero(header);
	header.v = 2;
	header.pt = impl->payload;
	header.ssrc = htonl(impl->ssrc);

	spa_zero(midi_header);

	iov[0].iov_base = &header;
	iov[0].iov_len = sizeof(header);
	iov[1].iov_base = &midi_header;
	iov[1].iov_len = sizeof(midi_header);
	iov[2].iov_base = buffer;
	iov[2].iov_len = 0;

	prev_offset = len = base = 0;
	max_size = impl->payload_size - sizeof(midi_header);

	while (spa_pod_parser_get_control_body(parser, &c, &c_body) >= 0) {
		uint32_t delta, offset;
		uint32_t size = c.value.size;
		const uint8_t *data = c_body;

		if (c.type != SPA_CONTROL_Midi)
			continue;

		offset = c.offset * impl->rate / rate;

		if (len > 0 && (len + size > max_size ||
		    offset - base > impl->psamples)) {
			/* flush packet when we have one and when it's either
			 * too large or has too much data. */
			if (len < 16) {
				midi_header.b = 0;
				midi_header.len = len;
				iov[1].iov_len = sizeof(midi_header) - 1;
			} else {
				midi_header.b = 1;
				midi_header.len = (len >> 8) & 0xf;
				midi_header.len_b = len & 0xff;
				iov[1].iov_len = sizeof(midi_header);
			}
			iov[2].iov_len = len;

			pw_log_trace_fp("sending %d timestamp:%d %u %u",
					len, timestamp + base,
					offset, impl->psamples);

			rtp_stream_queue_iov(impl, iov, 3);

			impl->seq++;
			len = 0;
		}
		if ((unsigned int)size > sizeof(buffer) || len > sizeof(buffer) - size) {
			pw_log_error("Buffer overflow prevented!");
			return; // FIXME: what to do instead?
		}
		if (len == 0) {
			/* start new packet */
			base = prev_offset = offset;
			header.sequence_number = htons(impl->seq);
			header.timestamp = htonl(impl->ts_offset + timestamp + base);

			memcpy(&buffer[len], data, size);
			len += size;
		} else {
			int res;
			delta = offset - prev_offset;
			prev_offset = offset;
			res = write_event(&buffer[len], sizeof(buffer) - len, delta, data, size);
			if (res < 0) {
				pw_log_warn("write_event error: %d", res);
				return;
			}
			len += res;
		}
	}
	if (len > 0) {
		/* flush last packet */
		if (len < 16) {
			midi_header.b = 0;
			midi_header.len = len;
			iov[1].iov_len = sizeof(midi_header) - 1;
		} else {
			midi_header.b = 1;
			midi_header.len = (len >> 8) & 0xf;
			midi_header.len_b = len & 0xff;
			iov[1].iov_len = sizeof(midi_header);
		}
		iov[2].iov_len = len;

		pw_log_trace_fp("sending %d timestamp:%d", len, base);
		rtp_stream_queue_iov(impl, iov, 3);
		impl->seq++;
	}
}

static void rtp_midi_process_capture(void *data)
{
	struct rtp_stream *impl = data;
	struct pw_buffer *buf;
	struct spa_data *d;
	uint32_t timestamp, rate;
	struct spa_pod_parser parser;
	struct spa_pod_frame frame;
	struct spa_pod_sequence seq;
	const void *seq_body;
	struct rtp_packet *p, *t;

	if ((buf = pw_stream_dequeue_buffer(impl->stream)) == NULL) {
		pw_log_info("Out of stream buffers: %m");
		return;
	}
	d = buf->buffer->datas;

	if (SPA_LIKELY(impl->io_position)) {
		rate = impl->io_position->clock.rate.denom;
		timestamp = impl->io_position->clock.position * impl->rate / rate;
	} else {
		rate = 10000;
		timestamp = 0;
	}


	spa_pod_parser_init_from_data(&parser, d[0].data, d[0].maxsize,
			d[0].chunk->offset, d[0].chunk->size);
	if (spa_pod_parser_push_sequence_body(&parser, &frame, &seq, &seq_body) < 0)
		goto done;

	if (!impl->have_sync) {
		pw_log_info("sync to timestamp:%u seq:%u ts_offset:%u SSRC:%u",
				timestamp, impl->seq, impl->ts_offset, impl->ssrc);
		impl->have_sync = true;
	}

	rtp_midi_queue_packets(impl, &parser, timestamp, rate);

	spa_list_for_each_safe(p, t, &impl->queued, link)
		rtp_stream_send_packet(impl, p);
done:
	pw_stream_queue_buffer(impl->stream, buf);
}

static int rtp_midi_init(struct rtp_stream *impl, enum spa_direction direction)
{
	if (direction == SPA_DIRECTION_INPUT)
		impl->stream_events.process = rtp_midi_process_capture;
	else
		impl->stream_events.process = rtp_midi_process_playback;
	return 0;
}
