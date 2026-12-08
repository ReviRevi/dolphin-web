// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "Common/GL/GLExtensions/GLExtensions.h"

class GLContext;

// Texture which we use to not disturb the other bindings.
constexpr GLenum GL_MUTABLE_TEXTURE_INDEX = GL_TEXTURE10;

#ifdef __EMSCRIPTEN__
// Running totals of WebGL work, read by the page (Module.dolphinGLStats -> a
// Uint32Array view: see OGLGfx). The page diffs them per second.
struct WebGLStats
{
  unsigned draws;
  unsigned buffer_uploads;
  unsigned buffer_kb;
  unsigned texture_uploads;
  unsigned texture_kb;
  unsigned shader_compiles;
  unsigned program_links;
  unsigned readbacks;
  unsigned efb_copies;
  unsigned texture_binds;
  unsigned program_binds;
  unsigned flushes;
  unsigned shader_failures;
  unsigned feedback_unbinds;
  unsigned vertex_depth_viewports;
  unsigned logic_op_draws;
};
// Triage switch read once from globalThis[name] (a number), default `def`.
int WebGLDebugFlag(const char* name, int def);
// WebGL: WEBGL_clip_cull_distance is available (gl_ClipDistance may be written).
inline bool g_webgl_clip_distance = false;
// GPU trace: console lines for draws [DOLPHIN_GL_TRACE_FROM, +DOLPHIN_GL_TRACE_COUNT).
bool WebGLTraceActive();
void WebGLTrace(const char* line);
inline WebGLStats g_webgl_stats{};
// JS-side WebGL call filter (see GLUtil.cpp): `dedup` drops state calls that
// change nothing; `batch` records runs of draws and uploads their vertex and
// index data in one call each before replaying them.
void WebGLInstallCallFilter(bool dedup, bool batch);
void WebGLSetStreamBuffers(GLuint vertex_buffer, GLuint index_buffer);
void WebGLBatchBegin();   // after a draw: start recording the following calls
void WebGLBatchFlush();   // before the frontend uses the picture
#define WEBGL_STAT(field, n) (g_webgl_stats.field += (n))
#else
#define WEBGL_STAT(field, n) ((void)0)
#endif

namespace GLUtil
{
GLuint CompileProgram(const std::string& vertexShader, const std::string& fragmentShader);
void EnablePrimitiveRestart(const GLContext* context);
}  // namespace GLUtil
