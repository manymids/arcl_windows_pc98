/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2026, manymids */
#pragma once

#ifdef __cplusplus
/* stdio MCP transport.  Poll is called only by the emulation thread.
 * layer_mask: bit0 = L0 ... bit4 = L4 (Control is always on); -1 = the
 * --mcp-layers value could not be read (the server reports it and exits). */
void arcl_mcp_start(int layer_mask);
void arcl_mcp_stop();
void arcl_mcp_poll();
void arcl_mcp_frame_advanced();
bool arcl_mcp_is_running();
void arcl_mcp_set_paused(BOOL paused);
void arcl_mcp_execute_frames(UINT frames);
BOOL arcl_mcp_execute_instruction(BOOL *frame_completed);
/* Same single step without touching the pause state (free-running frames). */
BOOL arcl_mcp_execute_instruction_running(BOOL *frame_completed);
/* TRUE while an instruction-stepped frame is open (stopped mid-frame). */
BOOL arcl_mcp_debug_frame_open();
/* Forget an open instruction-stepped frame (before a state load or reset). */
void arcl_mcp_discard_debug_frame();
void arcl_mcp_capture_rewind();
/* Called by the emulation thread before each free-running frame.  Returns true
 * when ARCL ran the frame itself (breakpoints armed, or an open stepped frame
 * to finish), false when the normal frame should run. */
bool arcl_mcp_free_run_frame();
/* --mcp-layers parser shared with np2arg.cpp: comma list
 * ("control,l0,l1", "all") or the old single number 0..4.  -1 = invalid. */
int arcl_mcp_parse_layers(const char *text);

/* UTF-8 text is converted to the emulator's built-in Shift-JIS auto-key
 * queue. These functions are called only on the emulation thread. */
bool arcl_mcp_queue_utf8_text(const char *utf8);
bool arcl_mcp_utf8_text_pending();
int arcl_mcp_utf8_text_progress();
unsigned int arcl_mcp_utf8_text_cancel();
void arcl_mcp_utf8_text_step();
#endif

/* Hooks called from the emulator core (C files): C linkage, C types only. */
#ifdef __cplusplus
extern "C" {
#endif
/* Physical-memory access, called by the memp_*_fast accessors; a no-op unless
 * an ARCL instruction step with watchpoints is running. */
void arcl_mcp_memory_access(UINT32 address, UINT length, BOOL write);
/* Linear address (CS base + EIP) of the instruction ia32_arcl_step is about
 * to execute. */
void arcl_mcp_instruction_begin(UINT32 linear_pc);
void arcl_mcp_audio_samples(const SINT32 *pcm, UINT frames);
/* Called by mousemng_getstat(): adds the MCP mouse movement to the x and y deltas
 * (consumed when clear != 0) and returns a uPD8255 button mask (0xff = no
 * MCP button held) to AND with the host buttons. */
UINT8 arcl_mcp_mouse_overlay(SINT16 *x, SINT16 *y, int clear);
#ifdef __cplusplus
}
#endif
