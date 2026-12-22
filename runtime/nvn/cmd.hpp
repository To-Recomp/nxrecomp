// A recorded NVN command: command buffers record these host-side and the queue plays them back on submit.
#pragma once
#include <cstring>
#include <memory>
#include <vector>
#include "model.hpp"

namespace nxrt::nvn {

enum class Op : uint16_t {
    // state
    BindBlend, BindChannelMask, BindColor, BindMultisample, BindPolygon, BindDepthStencil, BindVertexAttrib, BindVertexStream,
    BindProgram, BindVertexBuffers, BindUniformBuffers, BindStorageBuffers, BindTextures, BindSamplers, SetPrimitiveRestart,
    SetViewports, SetScissors, SetDepthRanges, SetDepthBounds, SetStencilValueMask, SetStencilMask, SetStencilRef, SetBlendColor,
    SetPointSize, SetLineWidth, SetPolygonOffsetClamp, SetAlphaRef, SetSampleMask, SetRasterizerDiscard, SetDepthClamp,
    SetRenderTargets, SetTexturePool, SetSamplerPool, SetShaderScratch, SetRenderEnable,
    // work
    DrawArrays, DrawElements, DrawArraysIndirect, DrawElementsIndirect, ClearColor, ClearDepthStencil,
    ClearTexture, CopyBufferToTexture, CopyTextureToBuffer, CopyTextureToTexture, CopyBufferToBuffer, ClearBuffer, UpdateUniformBuffer,
    Downsample, Barrier, FenceSync, WaitSync, SignalEvent, WaitEvent, CallCommands, ReportValue, DrawTexture,
    Nop,
};

struct Cmd {
    Op op = Op::Nop;
    uint32_t u = 0;                             // small integer argument (stage, primitive, mode, ...)
    uint64_t a[6] = {};                         // scalar arguments (addresses, counts, float bit patterns)
    std::vector<uint64_t> v;                    // arrays (buffer ranges, handles, viewport floats)
    std::shared_ptr<HostObj> o0, o1, o2;        // referenced objects (kept alive while queued)
    ViewDesc v0, v1;
    uint8_t state[40] = {};                     // by-value copy of a state object
    float f(int i) const { float x; uint32_t b = uint32_t(a[i]); std::memcpy(&x, &b, 4); return x; }
    static uint64_t bits(float x) { uint32_t b; std::memcpy(&b, &x, 4); return b; }
};
using CmdList = std::vector<Cmd>;

} // namespace nxrt::nvn
