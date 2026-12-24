// Command buffers: every call records a host-side command (cmd.hpp); the queue plays the list back on the GPU thread.
#include <cstring>
#include <cstdio>
#include "nvn_state.hpp"

namespace nxrt::nvn {
namespace {

#define FN(NAME) t.add("nvn" NAME, +[](Ctx& c)

std::shared_ptr<CmdBufObj> cb_of(Ctx& c, const char* what) {
    auto cb = obj_at<CmdBufObj>(c, c.x[0], T_CommandBuffer, what);
    return cb;
}
// Appends to the buffer being recorded; recording outside Begin/EndRecording is a bug in the game.
Cmd& rec(Ctx& c, CmdBufObj& cb, Op op, const char* what) {
    if (!cb.recording) nvn_fatal(c, "%s outside nvnCommandBufferBeginRecording/EndRecording", what);
    cb.cur.emplace_back(); cb.cur.back().op = op; cb.recorded_bytes += 16;
    return cb.cur.back();
}
void copy_state(Cmd& m, Ctx& c, uint64_t addr, size_t n) { std::memcpy(m.state, hp(c, addr), n); }
uint64_t bits(float f) { return Cmd::bits(f); }

// All the plain "record this op" variants share the same prologue.
#define REC(OP, WHAT) auto cb = cb_of(c, "nvnCommandBuffer" WHAT); Cmd& m = rec(c, *cb, Op::OP, "nvnCommandBuffer" WHAT)

void draw_elements(Ctx& c, uint32_t mode, uint32_t type, int count, uint64_t addr, int base_vertex, int base_instance, int instances, const char* what) {
    auto cb = cb_of(c, what); Cmd& m = rec(c, *cb, Op::DrawElements, what);
    m.u = mode; m.a[0] = uint64_t(count); m.a[1] = addr; m.a[2] = uint64_t(int64_t(base_vertex)); m.a[3] = (uint64_t(uint32_t(instances)) << 32) | uint32_t(base_instance); m.a[4] = type;
}

void register_basic(FnTable& t) {
    FN("CommandBufferInitialize") { make_obj(c, c.x[0], T_CommandBuffer, std::make_shared<CmdBufObj>()); c.x[0] = 1; });
    FN("CommandBufferFinalize") { release_obj(c, c.x[0], T_CommandBuffer, "nvnCommandBufferFinalize"); });
    FN("CommandBufferSetDebugLabel") {});
    FN("CommandBufferSetMemoryCallback") { cb_of(c, "nvnCommandBufferSetMemoryCallback")->cb_fn = c.x[1]; });
    FN("CommandBufferSetMemoryCallbackData") { cb_of(c, "nvnCommandBufferSetMemoryCallbackData")->cb_data = c.x[1]; });
    FN("CommandBufferGetMemoryCallback") { c.x[0] = cb_of(c, "nvnCommandBufferGetMemoryCallback")->cb_fn; });
    FN("CommandBufferGetMemoryCallbackData") { c.x[0] = cb_of(c, "nvnCommandBufferGetMemoryCallbackData")->cb_data; });
    FN("CommandBufferSetCommandMemoryCallbackEnabled") {});
    FN("CommandBufferSetControlMemoryCallbackEnabled") {});
    // Command/control memory is only bookkeeping here: commands are recorded in host memory, which never runs out.
    FN("CommandBufferAddCommandMemory") { cb_of(c, "nvnCommandBufferAddCommandMemory")->cmd_mem_size += c.x[3]; });
    FN("CommandBufferAddControlMemory") { cb_of(c, "nvnCommandBufferAddControlMemory")->ctl_mem_size += c.x[2]; });
    FN("CommandBufferGetCommandMemorySize") { c.x[0] = std::max<uint64_t>(cb_of(c, "nvnCommandBufferGetCommandMemorySize")->cmd_mem_size, 1u << 20); });
    FN("CommandBufferGetCommandMemoryUsed") { c.x[0] = 0; });
    FN("CommandBufferGetCommandMemoryFree") { c.x[0] = 1u << 20; });
    FN("CommandBufferGetControlMemorySize") { c.x[0] = std::max<uint64_t>(cb_of(c, "nvnCommandBufferGetControlMemorySize")->ctl_mem_size, 1u << 20); });
    FN("CommandBufferGetControlMemoryUsed") { c.x[0] = 0; });
    FN("CommandBufferGetControlMemoryFree") { c.x[0] = 1u << 20; });
    FN("CommandBufferIsRecording") { c.x[0] = cb_of(c, "nvnCommandBufferIsRecording")->recording; });
    FN("CommandBufferBeginRecording") {
        auto cb = cb_of(c, "nvnCommandBufferBeginRecording");
        if (cb->recording) nvn_fatal(c, "nvnCommandBufferBeginRecording while already recording");
        cb->recording = true; cb->cur.clear(); });
    FN("CommandBufferEndRecording") {
        auto cb = cb_of(c, "nvnCommandBufferEndRecording"); Nvn& n = nvn_of(c);
        if (!cb->recording) nvn_fatal(c, "nvnCommandBufferEndRecording without BeginRecording");
        cb->recording = false;
        auto list = std::make_shared<const CmdList>(std::move(cb->cur)); cb->cur.clear();
        uint64_t id;
        {
            std::lock_guard<std::mutex> lk(n.hm);
            id = n.next_list++; n.lists[id] = list;
            cb->handles.emplace_back(id, list);
            while (cb->handles.size() > 64) { n.lists.erase(cb->handles.front().first); cb->handles.pop_front(); }
        }
        c.x[0] = id; });
    FN("CommandBufferCallCommands") {
        REC(CallCommands, "CallCommands"); int n = I(c, 1);
        for (int i = 0; i < n; i++) m.v.push_back(*gp<uint64_t>(c, c.x[2] + 8u * uint64_t(i))); });
    FN("CommandBufferCopyCommands") {
        REC(CallCommands, "CopyCommands"); int n = I(c, 1);
        for (int i = 0; i < n; i++) m.v.push_back(*gp<uint64_t>(c, c.x[2] + 8u * uint64_t(i))); });
    FN("CommandBufferSetCopyRowStride") { cb_of(c, "nvnCommandBufferSetCopyRowStride")->copy_row_stride = c.x[1]; });
    FN("CommandBufferSetCopyImageStride") { cb_of(c, "nvnCommandBufferSetCopyImageStride")->copy_image_stride = c.x[1]; });
    FN("CommandBufferGetCopyRowStride") { c.x[0] = cb_of(c, "nvnCommandBufferGetCopyRowStride")->copy_row_stride; });
    FN("CommandBufferGetCopyImageStride") { c.x[0] = cb_of(c, "nvnCommandBufferGetCopyImageStride")->copy_image_stride; });
    for (const char* n : {"PushDebugGroupStatic", "PushDebugGroupDynamic", "PushDebugGroup", "PopDebugGroup", "PopDebugGroupId", "InsertDebugMarkerStatic", "InsertDebugMarkerDynamic",
                          "InsertDebugMarker", "InsertCheckpointStatic", "InsertCheckpointDynamic"}) { (void)n; }
    t.add("nvnCommandBufferPushDebugGroupStatic", +[](Ctx&) {}); t.add("nvnCommandBufferPushDebugGroupDynamic", +[](Ctx&) {}); t.add("nvnCommandBufferPushDebugGroup", +[](Ctx&) {});
    t.add("nvnCommandBufferPopDebugGroup", +[](Ctx&) {}); t.add("nvnCommandBufferPopDebugGroupId", +[](Ctx&) {});
    t.add("nvnCommandBufferInsertDebugMarkerStatic", +[](Ctx&) {}); t.add("nvnCommandBufferInsertDebugMarkerDynamic", +[](Ctx&) {}); t.add("nvnCommandBufferInsertDebugMarker", +[](Ctx&) {});
    t.add("nvnCommandBufferInsertCheckpointStatic", +[](Ctx&) {}); t.add("nvnCommandBufferInsertCheckpointDynamic", +[](Ctx&) {});
}

void register_state_binds(FnTable& t) {
    FN("CommandBufferBindBlendState") { REC(BindBlend, "BindBlendState"); copy_state(m, c, c.x[1], 8); });
    FN("CommandBufferBindChannelMaskState") { REC(BindChannelMask, "BindChannelMaskState"); copy_state(m, c, c.x[1], 4); });
    FN("CommandBufferBindColorState") { REC(BindColor, "BindColorState"); copy_state(m, c, c.x[1], 4); });
    FN("CommandBufferBindMultisampleState") { REC(BindMultisample, "BindMultisampleState"); copy_state(m, c, c.x[1], 24); });
    FN("CommandBufferBindPolygonState") { REC(BindPolygon, "BindPolygonState"); copy_state(m, c, c.x[1], 4); });
    FN("CommandBufferBindDepthStencilState") { REC(BindDepthStencil, "BindDepthStencilState"); copy_state(m, c, c.x[1], 8); });
    FN("CommandBufferBindVertexAttribState") {
        auto cb = cb_of(c, "nvnCommandBufferBindVertexAttribState"); int n = I(c, 1);
        for (int i = 0; i < n; i++) { Cmd& m = rec(c, *cb, Op::BindVertexAttrib, "nvnCommandBufferBindVertexAttribState"); m.u = uint32_t(i); copy_state(m, c, c.x[2] + 4u * uint64_t(i), 4); } });
    FN("CommandBufferBindVertexStreamState") {
        auto cb = cb_of(c, "nvnCommandBufferBindVertexStreamState"); int n = I(c, 1);
        for (int i = 0; i < n; i++) { Cmd& m = rec(c, *cb, Op::BindVertexStream, "nvnCommandBufferBindVertexStreamState"); m.u = uint32_t(i); copy_state(m, c, c.x[2] + 8u * uint64_t(i), 8); } });
    FN("CommandBufferBindProgram") { REC(BindProgram, "BindProgram"); m.o0 = c.x[1] ? obj_at<ProgramObj>(c, c.x[1], T_Program, "nvnCommandBufferBindProgram") : nullptr; m.u = U(c, 2); });   // Unity binds NULL to unbind
    FN("CommandBufferBindVertexBuffer") { REC(BindVertexBuffers, "BindVertexBuffer"); m.a[0] = c.x[1]; m.v = {c.x[2], c.x[3]}; });
    FN("CommandBufferBindVertexBuffers") {
        REC(BindVertexBuffers, "BindVertexBuffers"); m.a[0] = c.x[1]; int n = I(c, 2);
        for (int i = 0; i < n; i++) { m.v.push_back(*gp<uint64_t>(c, c.x[3] + 16u * uint64_t(i))); m.v.push_back(*gp<uint64_t>(c, c.x[3] + 16u * uint64_t(i) + 8)); } });
    FN("CommandBufferBindUniformBuffer") { REC(BindUniformBuffers, "BindUniformBuffer"); m.u = U(c, 1); m.a[0] = c.x[2]; m.v = {c.x[3], c.x[4]}; });
    FN("CommandBufferBindUniformBuffers") {
        REC(BindUniformBuffers, "BindUniformBuffers"); m.u = U(c, 1); m.a[0] = c.x[2]; int n = I(c, 3);
        for (int i = 0; i < n; i++) { m.v.push_back(*gp<uint64_t>(c, c.x[4] + 16u * uint64_t(i))); m.v.push_back(*gp<uint64_t>(c, c.x[4] + 16u * uint64_t(i) + 8)); } });
    FN("CommandBufferBindStorageBuffer") { REC(BindStorageBuffers, "BindStorageBuffer"); (void)m; });
    FN("CommandBufferBindStorageBuffers") { REC(BindStorageBuffers, "BindStorageBuffers"); (void)m; });
    FN("CommandBufferBindTexture") { REC(BindTextures, "BindTexture"); m.u = U(c, 1); m.a[0] = c.x[2]; m.v = {c.x[3]}; });
    FN("CommandBufferBindTextures") {
        REC(BindTextures, "BindTextures"); m.u = U(c, 1); m.a[0] = c.x[2]; int n = I(c, 3);
        for (int i = 0; i < n; i++) m.v.push_back(*gp<uint64_t>(c, c.x[4] + 8u * uint64_t(i))); });
    FN("CommandBufferBindSeparateTexture") { REC(BindTextures, "BindSeparateTexture"); m.u = U(c, 1); m.a[0] = c.x[2]; m.a[1] = 1; m.v = {c.x[3]}; });
    FN("CommandBufferBindSeparateTextures") {
        REC(BindTextures, "BindSeparateTextures"); m.u = U(c, 1); m.a[0] = c.x[2]; m.a[1] = 1; int n = I(c, 3);
        for (int i = 0; i < n; i++) m.v.push_back(*gp<uint64_t>(c, c.x[4] + 8u * uint64_t(i))); });
    FN("CommandBufferBindSeparateSampler") { REC(BindSamplers, "BindSeparateSampler"); m.u = U(c, 1); m.a[0] = c.x[2]; m.v = {c.x[3]}; });
    FN("CommandBufferBindSeparateSamplers") {
        REC(BindSamplers, "BindSeparateSamplers"); m.u = U(c, 1); m.a[0] = c.x[2]; int n = I(c, 3);
        for (int i = 0; i < n; i++) m.v.push_back(*gp<uint64_t>(c, c.x[4] + 8u * uint64_t(i))); });
    FN("CommandBufferSetPrimitiveRestart") { REC(SetPrimitiveRestart, "SetPrimitiveRestart"); m.u = c.x[1] & 1; m.a[0] = c.x[2]; });
    FN("CommandBufferSetViewport") {
        REC(SetViewports, "SetViewport"); m.a[0] = 0;
        for (int i = 0; i < 4; i++) m.v.push_back(bits(float(I(c, 1 + i)))); });
    FN("CommandBufferSetViewports") {
        REC(SetViewports, "SetViewports"); m.a[0] = c.x[1]; int n = I(c, 2);
        for (int i = 0; i < n * 4; i++) m.v.push_back(*gp<uint32_t>(c, c.x[3] + 4u * uint64_t(i))); });
    FN("CommandBufferSetScissor") { REC(SetScissors, "SetScissor"); m.a[0] = 0; for (int i = 0; i < 4; i++) m.v.push_back(uint32_t(I(c, 1 + i))); });
    FN("CommandBufferSetScissors") {
        REC(SetScissors, "SetScissors"); m.a[0] = c.x[1]; int n = I(c, 2);
        for (int i = 0; i < n * 4; i++) m.v.push_back(*gp<uint32_t>(c, c.x[3] + 4u * uint64_t(i))); });
    FN("CommandBufferSetDepthRange") { REC(SetDepthRanges, "SetDepthRange"); m.a[0] = 0; m.v = {bits(F(c, 0)), bits(F(c, 1))}; });
    FN("CommandBufferSetDepthRanges") {
        REC(SetDepthRanges, "SetDepthRanges"); m.a[0] = c.x[1]; int n = I(c, 2);
        for (int i = 0; i < n * 2; i++) m.v.push_back(*gp<uint32_t>(c, c.x[3] + 4u * uint64_t(i))); });
    FN("CommandBufferSetDepthBounds") { REC(SetDepthBounds, "SetDepthBounds"); m.u = c.x[1] & 1; m.a[0] = bits(F(c, 0)); m.a[1] = bits(F(c, 1)); });
    FN("CommandBufferSetStencilValueMask") { REC(SetStencilValueMask, "SetStencilValueMask"); m.u = U(c, 1); m.a[0] = c.x[2]; });
    FN("CommandBufferSetStencilMask") { REC(SetStencilMask, "SetStencilMask"); m.u = U(c, 1); m.a[0] = c.x[2]; });
    FN("CommandBufferSetStencilRef") { REC(SetStencilRef, "SetStencilRef"); m.u = U(c, 1); m.a[0] = c.x[2]; });
    FN("CommandBufferSetBlendColor") { REC(SetBlendColor, "SetBlendColor"); for (int i = 0; i < 4; i++) m.a[i] = *gp<uint32_t>(c, c.x[1] + 4u * uint64_t(i)); });
    FN("CommandBufferSetPointSize") { REC(SetPointSize, "SetPointSize"); m.a[0] = bits(F(c, 0)); });
    FN("CommandBufferSetLineWidth") { REC(SetLineWidth, "SetLineWidth"); m.a[0] = bits(F(c, 0)); });
    FN("CommandBufferSetPolygonOffsetClamp") { REC(SetPolygonOffsetClamp, "SetPolygonOffsetClamp"); m.a[0] = bits(F(c, 0)); m.a[1] = bits(F(c, 1)); m.a[2] = bits(F(c, 2)); });
    FN("CommandBufferSetAlphaRef") { REC(SetAlphaRef, "SetAlphaRef"); m.a[0] = bits(F(c, 0)); });
    FN("CommandBufferSetSampleMask") { REC(SetSampleMask, "SetSampleMask"); m.a[0] = c.x[1]; });
    FN("CommandBufferSetRasterizerDiscard") { REC(SetRasterizerDiscard, "SetRasterizerDiscard"); m.u = c.x[1] & 1; });
    FN("CommandBufferSetDepthClamp") { REC(SetDepthClamp, "SetDepthClamp"); m.u = c.x[1] & 1; });
    FN("CommandBufferSetRenderEnable") { REC(SetRenderEnable, "SetRenderEnable"); m.u = c.x[1] & 1; });
    FN("CommandBufferSetTexturePool") { REC(SetTexturePool, "SetTexturePool"); if (c.x[1]) m.o0 = obj_at<TexPool>(c, c.x[1], T_TexturePool, "nvnCommandBufferSetTexturePool"); });
    FN("CommandBufferSetSamplerPool") { REC(SetSamplerPool, "SetSamplerPool"); if (c.x[1]) m.o0 = obj_at<SamplerPoolObj>(c, c.x[1], T_SamplerPool, "nvnCommandBufferSetSamplerPool"); });
    FN("CommandBufferSetShaderScratchMemory") { REC(SetShaderScratch, "SetShaderScratchMemory"); (void)m; });
    FN("CommandBufferSetRenderTargets") {
        REC(SetRenderTargets, "SetRenderTargets"); int n = I(c, 1);
        if (n < 0 || n > 8) nvn_fatal(c, "nvnCommandBufferSetRenderTargets with %d targets", n);
        auto set = std::make_shared<RtSet>();
        for (int i = 0; i < n; i++) {
            auto tx = obj_at<TextureObj>(c, *gp<uint64_t>(c, c.x[2] + 8u * uint64_t(i)), T_Texture, "nvnCommandBufferSetRenderTargets");
            uint64_t vp = c.x[3] ? *gp<uint64_t>(c, c.x[3] + 8u * uint64_t(i)) : 0;
            set->v.emplace_back(tx, read_view(c, vp));
        }
        m.u = uint32_t(n); m.o0 = set;
        if (c.x[4]) { m.o1 = obj_at<TextureObj>(c, c.x[4], T_Texture, "nvnCommandBufferSetRenderTargets"); m.v0 = read_view(c, c.x[5]); } });
}

void register_work(FnTable& t) {
    FN("CommandBufferDrawArrays") { REC(DrawArrays, "DrawArrays"); m.u = U(c, 1); m.a[0] = uint64_t(int64_t(I(c, 2))); m.a[1] = uint64_t(I(c, 3)); m.a[2] = 0; m.a[3] = 1; });
    FN("CommandBufferDrawArraysInstanced") {
        REC(DrawArrays, "DrawArraysInstanced"); m.u = U(c, 1); m.a[0] = uint64_t(int64_t(I(c, 2))); m.a[1] = uint64_t(I(c, 3)); m.a[2] = U(c, 4); m.a[3] = U(c, 5); });
    FN("CommandBufferDrawElements") { draw_elements(c, U(c, 1), U(c, 2), I(c, 3), c.x[4], 0, 0, 1, "nvnCommandBufferDrawElements"); });
    FN("CommandBufferDrawElementsBaseVertex") { draw_elements(c, U(c, 1), U(c, 2), I(c, 3), c.x[4], I(c, 5), 0, 1, "nvnCommandBufferDrawElementsBaseVertex"); });
    FN("CommandBufferDrawElementsInstanced") { draw_elements(c, U(c, 1), U(c, 2), I(c, 3), c.x[4], I(c, 5), I(c, 6), I(c, 7), "nvnCommandBufferDrawElementsInstanced"); });
    FN("CommandBufferDrawArraysIndirect") { REC(DrawArraysIndirect, "DrawArraysIndirect"); m.u = U(c, 1); m.a[0] = c.x[2]; });
    FN("CommandBufferDrawElementsIndirect") { REC(DrawElementsIndirect, "DrawElementsIndirect"); m.u = U(c, 1); m.a[2] = U(c, 2); m.a[1] = c.x[3]; m.a[0] = c.x[4]; });
    FN("CommandBufferClearColor") {
        REC(ClearColor, "ClearColor"); m.a[0] = c.x[1]; m.a[1] = 'f'; m.u = U(c, 3); std::memcpy(m.state, hp(c, c.x[2]), 16); });
    FN("CommandBufferClearColori") {
        REC(ClearColor, "ClearColori"); m.a[0] = c.x[1]; m.a[1] = 'i'; m.u = U(c, 3); std::memcpy(m.state, hp(c, c.x[2]), 16); });
    FN("CommandBufferClearColorui") {
        REC(ClearColor, "ClearColorui"); m.a[0] = c.x[1]; m.a[1] = 'u'; m.u = U(c, 3); std::memcpy(m.state, hp(c, c.x[2]), 16); });
    FN("CommandBufferClearDepthStencil") { REC(ClearDepthStencil, "ClearDepthStencil"); m.a[0] = bits(F(c, 0)); m.a[1] = c.x[1] & 1; m.a[2] = c.x[2]; m.a[3] = c.x[3]; });
    auto clear_tex = [](Ctx& c, char kind) {
        auto cb = cb_of(c, "nvnCommandBufferClearTexture"); Cmd& m = rec(c, *cb, Op::ClearTexture, "nvnCommandBufferClearTexture");
        m.o0 = obj_at<TextureObj>(c, c.x[1], T_Texture, "nvnCommandBufferClearTexture"); m.v0 = read_view(c, c.x[2]);
        std::memcpy(m.state, hp(c, c.x[3]), 24); m.a[1] = uint64_t(kind); m.u = U(c, 5);
        m.v.assign(2, 0); std::memcpy(m.v.data(), hp(c, c.x[4]), 16);
    };
    (void)clear_tex;
    FN("CommandBufferClearTexture") {
        REC(ClearTexture, "ClearTexture"); m.o0 = obj_at<TextureObj>(c, c.x[1], T_Texture, "nvnCommandBufferClearTexture"); m.v0 = read_view(c, c.x[2]);
        std::memcpy(m.state, hp(c, c.x[3]), 24); m.a[1] = 'f'; m.v.assign(2, 0); std::memcpy(m.v.data(), hp(c, c.x[4]), 16); });
    FN("CommandBufferClearTexturei") {
        REC(ClearTexture, "ClearTexturei"); m.o0 = obj_at<TextureObj>(c, c.x[1], T_Texture, "nvnCommandBufferClearTexturei"); m.v0 = read_view(c, c.x[2]);
        std::memcpy(m.state, hp(c, c.x[3]), 24); m.a[1] = 'i'; m.v.assign(2, 0); std::memcpy(m.v.data(), hp(c, c.x[4]), 16); });
    FN("CommandBufferClearTextureui") {
        REC(ClearTexture, "ClearTextureui"); m.o0 = obj_at<TextureObj>(c, c.x[1], T_Texture, "nvnCommandBufferClearTextureui"); m.v0 = read_view(c, c.x[2]);
        std::memcpy(m.state, hp(c, c.x[3]), 24); m.a[1] = 'u'; m.v.assign(2, 0); std::memcpy(m.v.data(), hp(c, c.x[4]), 16); });
    FN("CommandBufferCopyBufferToTexture") {
        REC(CopyBufferToTexture, "CopyBufferToTexture"); m.a[0] = c.x[1]; m.o0 = obj_at<TextureObj>(c, c.x[2], T_Texture, "nvnCommandBufferCopyBufferToTexture");
        m.v0 = read_view(c, c.x[3]); std::memcpy(m.state, hp(c, c.x[4]), 24); m.a[2] = cb->copy_row_stride; m.a[3] = cb->copy_image_stride;
        if (nvn_of(c).cfg.log) { const int* q = reinterpret_cast<const int*>(m.state); std::fprintf(stderr, "[nvn] CopyBufferToTexture obj %llu region {%d %d %d %d %d %d} rs %llu is %llu flags %llu lr 0x%llx\n", (unsigned long long)static_cast<TextureObj&>(*m.o0).id, q[0], q[1], q[2], q[3], q[4], q[5], (unsigned long long)m.a[2], (unsigned long long)m.a[3], (unsigned long long)c.x[5], (unsigned long long)c.x[30]); } });
    FN("CommandBufferCopyTextureToBuffer") {
        REC(CopyTextureToBuffer, "CopyTextureToBuffer"); m.o0 = obj_at<TextureObj>(c, c.x[1], T_Texture, "nvnCommandBufferCopyTextureToBuffer");
        m.v0 = read_view(c, c.x[2]); std::memcpy(m.state, hp(c, c.x[3]), 24); m.a[0] = c.x[4]; m.a[2] = cb->copy_row_stride; m.a[3] = cb->copy_image_stride; });
    FN("CommandBufferCopyTextureToTexture") {
        REC(CopyTextureToTexture, "CopyTextureToTexture");
        m.o0 = obj_at<TextureObj>(c, c.x[1], T_Texture, "nvnCommandBufferCopyTextureToTexture"); m.v0 = read_view(c, c.x[2]); std::memcpy(m.state, hp(c, c.x[3]), 24);
        m.o1 = obj_at<TextureObj>(c, c.x[4], T_Texture, "nvnCommandBufferCopyTextureToTexture"); m.v1 = read_view(c, c.x[5]); std::memcpy(m.state + 24, hp(c, c.x[6]), 12); });
    FN("CommandBufferCopyBufferToBuffer") { REC(CopyBufferToBuffer, "CopyBufferToBuffer"); m.a[0] = c.x[1]; m.a[1] = c.x[2]; m.a[2] = c.x[3]; });
    FN("CommandBufferClearBuffer") { REC(ClearBuffer, "ClearBuffer"); m.a[0] = c.x[1]; m.a[1] = c.x[2]; m.a[2] = U(c, 3); });
    FN("CommandBufferUpdateUniformBuffer") {
        REC(UpdateUniformBuffer, "UpdateUniformBuffer"); m.a[0] = c.x[1]; m.a[1] = c.x[3]; m.a[2] = c.x[4];
        m.v.assign((c.x[4] + 7) / 8, 0); std::memcpy(m.v.data(), hp(c, c.x[5]), c.x[4]); });
    FN("CommandBufferDownsample") { REC(Downsample, "Downsample"); m.o0 = obj_at<TextureObj>(c, c.x[1], T_Texture, "nvnCommandBufferDownsample"); m.o1 = obj_at<TextureObj>(c, c.x[2], T_Texture, "nvnCommandBufferDownsample"); });
    FN("CommandBufferBarrier") { REC(Barrier, "Barrier"); m.u = U(c, 1); });
    FN("CommandBufferWaitSync") { REC(WaitSync, "WaitSync"); m.o0 = obj_at<SyncObj>(c, c.x[1], T_Sync, "nvnCommandBufferWaitSync"); });
    FN("CommandBufferFenceSync") { if (nvn_of(c).cfg.log) std::fprintf(stderr, "[nvn] CommandBufferFenceSync(sync 0x%llx)\n", (unsigned long long)c.x[1]); REC(FenceSync, "FenceSync"); auto s = obj_at<SyncObj>(c, c.x[1], T_Sync, "nvnCommandBufferFenceSync"); { std::lock_guard<std::mutex> lk(s->m); s->fences++; s->signaled = false; } m.o0 = s; });
    FN("CommandBufferSignalEvent") { REC(SignalEvent, "SignalEvent"); m.o0 = obj_at<EventObj>(c, c.x[1], T_Event, "nvnCommandBufferSignalEvent"); m.u = U(c, 2); m.a[0] = U(c, 5); });
    FN("CommandBufferWaitEvent") { REC(WaitEvent, "WaitEvent"); m.o0 = obj_at<EventObj>(c, c.x[1], T_Event, "nvnCommandBufferWaitEvent"); m.u = U(c, 2); m.a[0] = U(c, 3); });
    FN("CommandBufferReportValue") { REC(ReportValue, "ReportValue"); m.a[0] = U(c, 1); m.a[1] = c.x[2]; });
    FN("CommandBufferReportCounter") { REC(ReportValue, "ReportCounter"); m.a[0] = 0; m.a[1] = c.x[2]; });
    FN("CommandBufferResetCounter") { REC(Nop, "ResetCounter"); (void)m; });
    FN("CommandBufferDiscardColor") { REC(Nop, "DiscardColor"); (void)m; });
    FN("CommandBufferDiscardDepthStencil") { REC(Nop, "DiscardDepthStencil"); (void)m; });
    FN("CommandBufferSetTiledCacheAction") { REC(Nop, "SetTiledCacheAction"); (void)m; });
    FN("CommandBufferSetTiledCacheTileSize") { REC(Nop, "SetTiledCacheTileSize"); (void)m; });
    FN("CommandBufferSaveZCullData") { REC(Nop, "SaveZCullData"); (void)m; });
    FN("CommandBufferRestoreZCullData") { REC(Nop, "RestoreZCullData"); (void)m; });
    FN("CommandBufferSetZCullZF32CompressionEnable") { REC(Nop, "SetZCullZF32CompressionEnable"); (void)m; });
    FN("CommandBufferOverrideSubtileSize") { REC(Nop, "OverrideSubtileSize"); (void)m; });
    FN("CommandBufferSetColorReductionEnable") { REC(Nop, "SetColorReductionEnable"); (void)m; });
    FN("CommandBufferSetColorReductionThresholds") { REC(Nop, "SetColorReductionThresholds"); (void)m; });
    FN("CommandBufferSetSubpixelPrecisionBias") { REC(Nop, "SetSubpixelPrecisionBias"); (void)m; });
    FN("CommandBufferSetConservativeRasterEnable") { REC(Nop, "SetConservativeRasterEnable"); (void)m; });
    FN("CommandBufferSetConservativeRasterDilate") { REC(Nop, "SetConservativeRasterDilate"); (void)m; });
    FN("CommandBufferSetProvokingVertexMode") { REC(Nop, "SetProvokingVertexMode"); (void)m; });
}

} // namespace

void register_command_fns(FnTable& t) { register_basic(t); register_state_binds(t); register_work(t); }

} // namespace nxrt::nvn
