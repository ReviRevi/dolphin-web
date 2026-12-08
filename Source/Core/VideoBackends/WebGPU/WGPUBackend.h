// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// WebGPU video backend for the browser (Emscripten) build. Rendering state lives
// in JavaScript (WGPURuntime.js); these classes hold integer handles into it.

#pragma once

#include <functional>

#include <memory>
#include <string>
#include <vector>

#include "VideoCommon/AbstractFramebuffer.h"
#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/AbstractPipeline.h"
#include "VideoCommon/AbstractShader.h"
#include "VideoCommon/AbstractStagingTexture.h"
#include "VideoCommon/AbstractTexture.h"
#include "VideoCommon/NativeVertexFormat.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VideoBackendBase.h"

namespace WGPU
{
// Set by the libretro frontend: size of the picture handed to RetroArch, and a
// callback that returns RetroArch's current framebuffer and presents the frame.
extern int g_surface_width;
extern int g_surface_height;
extern unsigned (*g_get_frontend_framebuffer)();
extern void (*g_frontend_present)(int width, int height);

// Starts creating the WebGPU device (asynchronous) as early as possible.
void Kick();
bool IsReady();

// GPU worker (DOLPHIN_GPU_WORKER=1 with dual core): WebGPU and the GPU loop run
// in their own worker thread.
bool WantGpuWorker();
bool StartGpuWorker();  // main thread, before the backend initializes
bool GpuWorkerActive();
void EnableGpuTicks(bool on);
// Main thread: draws the worker's newest frame into RetroArch's framebuffer;
// returns (w << 16) | h, or 0 when there is no new frame.
int MainPresent(unsigned fbo);
// Runs op on the GPU worker (synchronously), or right here without it.
void RunOnGpuWorker(const std::function<void()>& op);

class Texture final : public AbstractTexture
{
public:
  Texture(const TextureConfig& config, int id) : AbstractTexture(config), m_id(id) {}
  ~Texture() override;
  void CopyRectangleFromTexture(const AbstractTexture* src, const MathUtil::Rectangle<int>& src_rect,
                                u32 src_layer, u32 src_level,
                                const MathUtil::Rectangle<int>& dst_rect, u32 dst_layer,
                                u32 dst_level) override;
  void ResolveFromTexture(const AbstractTexture* src, const MathUtil::Rectangle<int>& rect,
                          u32 layer, u32 level) override;
  void Load(u32 level, u32 width, u32 height, u32 row_length, const u8* buffer, size_t buffer_size,
            u32 layer) override;
  int GetId() const { return m_id; }

private:
  int m_id;
};

class StagingTexture final : public AbstractStagingTexture
{
public:
  StagingTexture(StagingTextureType type, const TextureConfig& config);
  ~StagingTexture() override;
  void CopyFromTexture(const AbstractTexture* src, const MathUtil::Rectangle<int>& src_rect,
                       u32 src_layer, u32 src_level,
                       const MathUtil::Rectangle<int>& dst_rect) override;
  void CopyToTexture(const MathUtil::Rectangle<int>& src_rect, AbstractTexture* dst,
                     const MathUtil::Rectangle<int>& dst_rect, u32 dst_layer,
                     u32 dst_level) override;
  bool Map() override;
  void Unmap() override;
  void Flush() override;

private:
  std::vector<u8> m_data;
  int m_id = 0;
};

class Framebuffer final : public AbstractFramebuffer
{
public:
  Framebuffer(AbstractTexture* color, AbstractTexture* depth,
              std::vector<AbstractTexture*> additional, AbstractTextureFormat color_format,
              AbstractTextureFormat depth_format, u32 width, u32 height, int id)
      : AbstractFramebuffer(color, depth, std::move(additional), color_format, depth_format,
                            width, height, 1, 1),
        m_id(id)
  {
  }
  ~Framebuffer() override;
  int GetId() const { return m_id; }

private:
  int m_id;
};

class Shader final : public AbstractShader
{
public:
  Shader(ShaderStage stage, int id) : AbstractShader(stage), m_id(id) {}
  ~Shader() override;
  int GetId() const { return m_id; }

private:
  int m_id;
};

class Pipeline final : public AbstractPipeline
{
public:
  Pipeline(const AbstractPipelineConfig& config, int id) : AbstractPipeline(config), m_id(id) {}
  ~Pipeline() override;
  int GetId() const { return m_id; }
  // Game pipelines are created asynchronously by the runtime; asks it until
  // the pipeline exists, then remembers.
  bool IsReady() const override;

private:
  int m_id;
  mutable bool m_ready = false;
};

class VertexFormat final : public NativeVertexFormat
{
public:
  explicit VertexFormat(const PortableVertexDeclaration& decl);
  int GetId() const { return m_id; }

private:
  int m_id;
};

class Gfx final : public AbstractGfx
{
public:
  Gfx();
  ~Gfx() override;

  bool IsHeadless() const override { return false; }
  std::unique_ptr<AbstractTexture> CreateTexture(const TextureConfig& config,
                                                 std::string_view name) override;
  std::unique_ptr<AbstractStagingTexture>
  CreateStagingTexture(StagingTextureType type, const TextureConfig& config) override;
  std::unique_ptr<AbstractFramebuffer>
  CreateFramebuffer(AbstractTexture* color_attachment, AbstractTexture* depth_attachment,
                    std::vector<AbstractTexture*> additional_color_attachments) override;
  std::unique_ptr<AbstractShader> CreateShaderFromSource(ShaderStage stage,
                                                         std::string_view source,
                                                         VideoCommon::ShaderIncluder* includer,
                                                         std::string_view name) override;
  std::unique_ptr<AbstractShader> CreateShaderFromBinary(ShaderStage stage, const void* data,
                                                         size_t length,
                                                         std::string_view name) override;
  std::unique_ptr<NativeVertexFormat>
  CreateNativeVertexFormat(const PortableVertexDeclaration& vtx_decl) override;
  std::unique_ptr<AbstractPipeline> CreatePipeline(const AbstractPipelineConfig& config,
                                                   const void* cache_data = nullptr,
                                                   size_t cache_data_length = 0) override;

  void SetPipeline(const AbstractPipeline* pipeline) override;
  void SetFramebuffer(AbstractFramebuffer* framebuffer) override;
  void SetAndDiscardFramebuffer(AbstractFramebuffer* framebuffer) override;
  void SetAndClearFramebuffer(AbstractFramebuffer* framebuffer, const ClearColor& color_value,
                              float depth_value) override;
  void ClearRegion(const MathUtil::Rectangle<int>& target_rc, bool color_enable,
                   bool alpha_enable, bool z_enable, u32 color, u32 z) override;
  void SetScissorRect(const MathUtil::Rectangle<int>& rc) override;
  void SetTexture(u32 index, const AbstractTexture* texture) override;
  void SetSamplerState(u32 index, const SamplerState& state) override;
  void UnbindTexture(const AbstractTexture* texture) override;
  void SetViewport(float x, float y, float width, float height, float near_depth,
                   float far_depth) override;
  void Draw(u32 base_vertex, u32 num_vertices) override;
  void DrawIndexed(u32 base_index, u32 num_indices, u32 base_vertex) override;
  bool BindBackbuffer(const ClearColor& clear_color = {}) override;
  void PresentBackbuffer() override;
  void Flush() override;
  void WaitForGPUIdle() override;
  SurfaceInfo GetSurfaceInfo() const override;

private:
  void EnsureBackbuffer();
  std::unique_ptr<Texture> m_backbuffer;
  std::unique_ptr<Framebuffer> m_backbuffer_fb;
  const Texture* m_bound_textures[16] = {};
};

class VertexManager final : public VertexManagerBase
{
public:
  ~VertexManager() override;
  bool Initialize() override;
  void UploadUtilityUniforms(const void* uniforms, u32 uniforms_size) override;
  bool UploadTexelBuffer(const void* data, u32 data_size, TexelBufferFormat format,
                         u32* out_offset) override;
  using VertexManagerBase::UploadTexelBuffer;

protected:
  void ResetBuffer(u32 vertex_stride) override;
  void CommitBuffer(u32 num_vertices, u32 vertex_stride, u32 num_indices, u32* out_base_vertex,
                    u32* out_base_index) override;
  void UploadUniforms() override;

private:
  u32 UniformAlloc(u32 size);
  void UploadUniformBlock(int slot, const void* data, u32 size);

  // Where the current batch started in the vertex and index rings.
  u32 m_vertex_start = 0;
  u32 m_index_start = 0;
};

class VideoBackend final : public VideoBackendBase
{
public:
  bool Initialize(const WindowSystemInfo& wsi) override;
  void Shutdown() override;
  std::string GetConfigName() const override { return CONFIG_NAME; }
  std::string GetDisplayName() const override { return "WebGPU"; }
  void InitBackendInfo(const WindowSystemInfo& wsi) override;
  static constexpr const char* CONFIG_NAME = "WebGPU";
};
}  // namespace WGPU
