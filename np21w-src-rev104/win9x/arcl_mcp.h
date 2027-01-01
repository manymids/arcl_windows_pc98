/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2026, manymids */
#pragma once

/* stdio MCP transport.  Poll is called only by the emulation thread. */
void arcl_mcp_start(int max_layer);
void arcl_mcp_stop();
void arcl_mcp_poll();
void arcl_mcp_frame_advanced();
bool arcl_mcp_is_running();
void arcl_mcp_set_paused(BOOL paused);
void arcl_mcp_execute_frames(UINT frames);
BOOL arcl_mcp_execute_instruction(BOOL *frame_completed);
void arcl_mcp_capture_rewind();

/* UTF-8 text is converted to the emulator's built-in Shift-JIS auto-key
 * queue. These functions are called only on the emulation thread. */
bool arcl_mcp_queue_utf8_text(const char *utf8);
bool arcl_mcp_utf8_text_pending();
void arcl_mcp_utf8_text_step();

/* Called by the physical-memory implementation while an ARCL debugger step
 * is active.  C linkage keeps this hook usable from the emulator core. */
#ifdef __cplusplus
extern "C" {
#endif
void arcl_mcp_memory_access(UINT32 address, UINT length, BOOL write);
void arcl_mcp_audio_samples(const SINT32 *pcm, UINT frames);
#ifdef __cplusplus
}
#endif
