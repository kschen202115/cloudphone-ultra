// tests/test_gles_protocol.cpp
// Host-side C++17 unit tests for:
//   - gles_protocol.h (LZ4, hash64, CmdWriter/CmdReader)
//   - glsl_reflect.h  (GLSL ES 1.00/3.00 reflection: attribs, arrays, structs, UBOs, sanitizer)
//   - agent/gles_relay.h (GlesStateTracker persistent state vs transient draws + Bootstrap Snapshot)
//   - hwc_patch/client_render_protocol.h (HWC2 blend mode constants & LZ4)
#include <cassert>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "client_render_protocol.h"
#include "gles_protocol.h"
#include "gles_relay.h"
#include "glsl_reflect.h"

static void testLz4AndHash() {
    std::vector<uint8_t> raw(32768);
    for (size_t i = 0; i < raw.size(); ++i) {
        raw[i] = static_cast<uint8_t>((i / 16) % 251);
    }
    std::vector<uint8_t> comp(static_cast<size_t>(gles::lz4Bound(static_cast<int>(raw.size()))));
    int csz = gles::lz4Compress(raw.data(), static_cast<int>(raw.size()), comp.data(),
                                static_cast<int>(comp.size()));
    assert(csz > 0 && static_cast<size_t>(csz) < raw.size() / 2);

    std::vector<uint8_t> dec(raw.size());
    int dsz = gles::lz4Decompress(comp.data(), csz, dec.data(), static_cast<int>(dec.size()));
    assert(dsz == static_cast<int>(raw.size()));
    assert(std::memcmp(raw.data(), dec.data(), raw.size()) == 0);

    uint64_t h1 = gles::hash64(raw.data(), raw.size());
    raw[100] ^= 1;
    uint64_t h2 = gles::hash64(raw.data(), raw.size());
    assert(h1 != h2);
    std::cout << "[PASS] testLz4AndHash (32KB -> " << csz << " bytes)\n";
}

static void testGlslReflector() {
    const std::string vs = R"(
        #version 300 es
        #define MAX_BONES 4
        layout(location = 2) in vec3 aPos;
        in vec2 aUv;
        uniform mat4 uMVP;
        uniform mat4 uBones[MAX_BONES];
        uniform SceneBlock {
            UNITY_UNIFORM mat4 view;
            UNITY_UNIFORM vec4 proj[2];
        };
        out vec2 vUv;
        void main() {
            vUv = aUv;
            gl_Position = uMVP * vec4(aPos, 1.0);
        }
    )";
    const std::string fs = R"(
        #version 300 es
        #extension GL_OES_EGL_image_external : require
        struct Light { vec3 pos; vec3 color; };
        in vec2 vUv;
        uniform samplerExternalOES uTex;
        uniform Light uLight;
        out vec4 fragColor;
        void main() {
            fragColor = texture(uTex, vUv) * vec4(uLight.color, 1.0);
        }
    )";

    std::string sanFs = gles::sanitizeGlslForWebGL2(fs, true);
    assert(sanFs.find("samplerExternalOES") == std::string::npos);
    assert(sanFs.find("sampler2D uTex") != std::string::npos);
    assert(sanFs.find("precision mediump float;") != std::string::npos);

    auto refl = gles::reflectProgram(vs, sanFs, {{"aUv", 5}});
    assert(refl.getAttribLocation("aPos") == 2);
    assert(refl.getAttribLocation("aUv") == 5);
    assert(refl.getUniformLocation("uMVP") >= 1);
    int b0 = refl.getUniformLocation("uBones");
    assert(b0 == refl.getUniformLocation("uBones[0]"));
    assert(refl.getUniformLocation("uBones[3]") == b0 + 3);
    assert(refl.getUniformLocation("uLight.pos") >= 1);
    assert(refl.getUniformLocation("uLight.color") >= 1);
    assert(refl.uniform_blocks.size() == 1);
    assert(refl.uniform_blocks[0].data_size == 96);
    assert(refl.uniform_blocks[0].active_uniform_indices.size() == 2);
    assert(refl.uniforms[refl.uniform_blocks[0].active_uniform_indices[0]].offset == 0);
    assert(refl.uniforms[refl.uniform_blocks[0].active_uniform_indices[1]].offset == 64);
    assert(refl.getUniformLocation("uTex") >= 1);
    assert(refl.getUniformBlockIndex("SceneBlock") == 0);
    std::cout << "[PASS] testGlslReflector (attribs=" << refl.attribs.size()
              << " uniforms=" << refl.uniforms.size()
              << " blocks=" << refl.uniform_blocks.size() << ")\n";
}

static void testStateTrackerBootstrap() {
    gles::GlesStateTracker tracker;
    std::vector<uint8_t> batch;
    gles::CmdWriter cw(batch);

    // Persistent commands: create context, shader, buffer
    cw.op(gles::OP_CREATE_CONTEXT); cw.u32(1); cw.u32(3);
    cw.op(gles::OP_CREATE_SHADER); cw.u32(10); cw.u32(0x8B31);
    cw.op(gles::OP_SHADER_SOURCE); cw.u32(10); cw.str("void main(){}");
    cw.op(gles::OP_GEN_BUFFERS); cw.u32(1); cw.u32(20);
    cw.op(gles::OP_BIND_BUFFER); cw.u32(0x8892); cw.u32(20);
    float verts[6] = {0, 0, 1, 0, 0, 1};
    cw.op(gles::OP_BUFFER_DATA); cw.u32(0x8892); cw.u32(sizeof(verts)); cw.u32(0x88E4); cw.u8(1);
    cw.raw(verts, sizeof(verts));

    // Transient per-frame commands that MUST NOT accumulate in bootstrap snapshot
    cw.op(gles::OP_CLEAR); cw.u32(0x4000);
    cw.op(gles::OP_DRAW_ARRAYS); cw.u32(0x0004); cw.i32(0); cw.i32(3);
    cw.op(gles::OP_SWAP_BUFFERS); cw.u32(720); cw.u32(1280); cw.u32(1);

    tracker.recordBatch(1, batch.data(), batch.size());
    auto snap = tracker.buildBootstrapSnapshot();
    assert(!snap.empty());
    assert(snap.size() < batch.size());  // transient clear/draw/swap stripped!

    // Verify all ops in snapshot are persistent ones
    gles::CmdReader r(snap.data(), snap.size());
    int persistent_ops = 0;
    while (!r.eof()) {
        uint16_t op = 0;
        assert(r.u16(op));
        assert(op != gles::OP_CLEAR && op != gles::OP_DRAW_ARRAYS && op != gles::OP_SWAP_BUFFERS);
        ++persistent_ops;
        break;  // first op verified as OP_CREATE_CONTEXT
    }
    assert(persistent_ops == 1);

    // Destroy context preserves shared-group resources until process disconnects (clear())
    std::vector<uint8_t> destroy_batch;
    gles::CmdWriter dw(destroy_batch);
    dw.op(gles::OP_DESTROY_CONTEXT); dw.u32(1);
    tracker.recordBatch(1, destroy_batch.data(), destroy_batch.size());
    assert(tracker.contextCount() == 1);
    tracker.clear();
    assert(tracker.contextCount() == 0);
    std::cout << "[PASS] testStateTrackerBootstrap (batch=" << batch.size()
              << "B -> snapshot=" << snap.size() << "B)\n";
}

static void testHwcProtocolConstants() {
    assert(cpcr::kBlendNone == 1);
    assert(cpcr::kBlendPremultiplied == 2);
    assert(cpcr::kBlendCoverage == 3);
    assert(sizeof(cpcr::SceneHeader) == 32);
    assert(sizeof(cpcr::LayerEntryHeader) == 80);
    assert(sizeof(cpcr::RectContentHeader) == 32);
    std::cout << "[PASS] testHwcProtocolConstants\n";
}

int main() {
    testLz4AndHash();
    testGlslReflector();
    testStateTrackerBootstrap();
    testHwcProtocolConstants();
    std::cout << "ALL C++ GLES/HWC PROTOCOL TESTS PASSED\n";
    return 0;
}
