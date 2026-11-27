/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef COMPRESS_DECODE_PROCESS_H
#define COMPRESS_DECODE_PROCESS_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <stdint.h>
/* Opaque handles; no Nova/runtime struct layout dependencies. */
intptr_t compress_decode_clock_ms(void);
intptr_t compress_decode_cancel_new(void);
void compress_decode_cancel_request(intptr_t token);
void compress_decode_cancel_free(intptr_t token);
intptr_t compress_decode_cancelled(intptr_t token);
intptr_t compress_decode_entered(intptr_t token);
intptr_t compress_decode_reaped(intptr_t token);
intptr_t compress_decode_pid(intptr_t token);
void compress_decode_mark_entered(intptr_t token);
void compress_decode_mark_reaped(intptr_t token);
intptr_t compress_decode_guard_new(intptr_t pid, intptr_t memory, intptr_t cpu_seconds,
                                  intptr_t deadline_ms, intptr_t token);
/* 0 = eligible, 1 = cancelled, 2 = deadline. Commit closes success eligibility. */
intptr_t compress_decode_guard_commit(intptr_t guard);
void compress_decode_guard_free(intptr_t guard);
intptr_t compress_decode_pin(const uint8_t* path, intptr_t len);
intptr_t compress_decode_pin_read(intptr_t pin, uint8_t* out, intptr_t len);
void compress_decode_pin_free(intptr_t pin);
intptr_t compress_worker_io_init(void);
intptr_t compress_worker_read(uint8_t* out, intptr_t len);
intptr_t compress_worker_write(const uint8_t* data, intptr_t len);
intptr_t compress_worker_limits(intptr_t memory, intptr_t cpu_seconds);
void compress_worker_exit(intptr_t code);
#endif
