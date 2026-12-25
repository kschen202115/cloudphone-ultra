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

    // Verify Unity #if/#else UNITY_UNIFORM + ATTRIBUTE_IN macro reflection
    const std::string unity_vs = R"(
        #version 300 es
        #define HLSLCC_ENABLE_UNIFORM_BUFFERS 1
        #if HLSLCC_ENABLE_UNIFORM_BUFFERS
        #define UNITY_UNIFORM
        #else
        #define UNITY_UNIFORM uniform
        #endif
        #if HLSLCC_ENABLE_UNIFORM_BUFFERS
        uniform UnityPerCamera {
        #endif
            UNITY_UNIFORM vec4 _Time;
            UNITY_UNIFORM vec3 _WorldSpaceCameraPos;
            UNITY_UNIFORM vec4 _ProjectionParams;
        #if HLSLCC_ENABLE_UNIFORM_BUFFERS
        };
        #endif
        in highp vec4 in_POSITION0;
        void main() { gl_Position = in_POSITION0; }
    )";
    auto urefl = gles::reflectProgram(unity_vs, "void main(){}", {});
    assert(urefl.uniform_blocks.size() == 1);
    assert(urefl.uniform_blocks[0].active_uniform_indices.size() == 3);
    assert(urefl.uniforms[urefl.uniform_blocks[0].active_uniform_indices[0]].offset == 0);
    assert(urefl.uniforms[urefl.uniform_blocks[0].active_uniform_indices[1]].offset == 16);
    assert(urefl.uniforms[urefl.uniform_blocks[0].active_uniform_indices[2]].offset == 32);

    const std::string blit_vs = R"(
        #version 300 es
        #define ATTRIBUTE_IN in
        ATTRIBUTE_IN vec4 vertex;
        uniform vec4 uvOffsetAndScale;
        void main() { gl_Position = vec4(vertex.xy, 0.0, 1.0); }
    )";
    auto brefl = gles::reflectProgram(blit_vs, "void main(){}", {});
    assert(brefl.getAttribLocation("vertex") == 0);
    assert(brefl.getUniformLocation("uvOffsetAndScale") >= 1);

    std::cout << "[PASS] testGlslReflector (attribs=" << refl.attribs.size()
              << " uniforms=" << refl.uniforms.size()
              << " blocks=" << refl.uniform_blocks.size() << ")\n";
}

static void testStateTrackerBootstrap() {
    gles::GlesStateTracker tracker;
    std::vector<uint8_t> batch;
    gles::CmdWriter cw(batch);

    // Persistent commands: create context, shader, program, buffer via GL_COPY_WRITE_BUFFER
    cw.op(gles::OP_CREATE_CONTEXT); cw.u32(1); cw.u32(3);
    cw.op(gles::OP_CREATE_SHADER); cw.u32(10); cw.u32(0x8B31);
    cw.op(gles::OP_SHADER_SOURCE); cw.u32(10); cw.str("void main(){}");
    cw.op(gles::OP_CREATE_PROGRAM); cw.u32(38);
    cw.op(gles::OP_USE_PROGRAM); cw.u32(38);
    // Persistent default-block uniform (_Color = 1,1,1,1) set once
    float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    cw.op(gles::OP_UNIFORM_4FV); cw.i32(1); cw.u32(1); cw.raw(color, sizeof(color));

    // Buffer allocated with GL_COPY_WRITE_BUFFER + GL_DYNAMIC_DRAW + NULL, then filled via OP_BUFFER_SUB_DATA
    cw.op(gles::OP_GEN_BUFFERS); cw.u32(1); cw.u32(20);
    cw.op(gles::OP_BIND_BUFFER); cw.u32(0x8F37); cw.u32(20);
    cw.op(gles::OP_BUFFER_DATA); cw.u32(0x8F37); cw.u32(16); cw.u32(0x88E8); cw.u8(0);
    float ubo_vals[4] = {2.0f, 3.0f, 4.0f, 5.0f};
    cw.op(gles::OP_BUFFER_SUB_DATA); cw.u32(0x8F37); cw.u32(0); cw.bytes(ubo_vals, sizeof(ubo_vals));
    cw.op(gles::OP_BIND_BUFFER_BASE); cw.u32(0x8A11); cw.u32(0); cw.u32(20);

    // Spam 200 per-frame default-VAO vertexAttribPointer calls + draws (must NOT bloat snapshot!)
    cw.op(gles::OP_BIND_BUFFER); cw.u32(0x8892); cw.u32(20);
    for (int i = 0; i < 200; ++i) {
        cw.op(gles::OP_VERTEX_ATTRIB_POINTER);
        cw.u32(0); cw.i32(4); cw.u32(0x1406); cw.u8(0); cw.i32(16); cw.u32(0);
        cw.op(gles::OP_CLEAR); cw.u32(0x4000);
        cw.op(gles::OP_DRAW_ARRAYS); cw.u32(0x0004); cw.i32(0); cw.i32(3);
    }
    cw.op(gles::OP_SWAP_BUFFERS); cw.u32(720); cw.u32(1280); cw.u32(1);

    tracker.recordBatch(1, batch.data(), batch.size());
    auto snap = tracker.buildBootstrapSnapshot();
    assert(!snap.empty());
    assert(snap.size() < 1024);  // 200 VAO-0 VAP + clear + draw calls deduplicated!

    // Walk snapshot and verify: buffer 20 has exact subdata bytes, uniform loc=1 restored, no draws
    bool saw_buf_data_with_bytes = false;
    bool saw_uniform_color = false;
    bool saw_ubo_bind = false;
    int vap_count = 0;
    gles::CmdReader r(snap.data(), snap.size());
    while (!r.eof()) {
        uint16_t op = 0;
        assert(r.u16(op));
        assert(op != gles::OP_CLEAR && op != gles::OP_DRAW_ARRAYS && op != gles::OP_SWAP_BUFFERS);
        if (op == gles::OP_CREATE_CONTEXT) { assert(r.skip(8)); }
        else if (op == gles::OP_CREATE_SHADER) { assert(r.skip(8)); }
        else if (op == gles::OP_SHADER_SOURCE) { uint32_t u; std::string s; assert(r.u32(u) && r.str(s)); }
        else if (op == gles::OP_CREATE_PROGRAM || op == gles::OP_USE_PROGRAM || op == gles::OP_BIND_VERTEX_ARRAY || op == gles::OP_ACTIVE_TEXTURE) { assert(r.skip(4)); }
        else if (op == gles::OP_GEN_BUFFERS) { uint32_t n; assert(r.u32(n) && r.skip(n * 4)); }
        else if (op == gles::OP_BIND_BUFFER || op == gles::OP_BIND_FRAMEBUFFER || op == gles::OP_SURFACE_RESIZE) { assert(r.skip(8)); }
        else if (op == gles::OP_BIND_BUFFER_BASE) { assert(r.skip(12)); saw_ubo_bind = true; }
        else if (op == gles::OP_BUFFER_DATA) {
            uint32_t tgt, sz, usg; uint8_t hd;
            assert(r.u32(tgt) && r.u32(sz) && r.u32(usg) && r.u8(hd));
            assert(sz == 16 && hd == 1);
            float got[4]{};
            assert(r.readRaw(got, 16));
            assert(got[0] == 2.0f && got[3] == 5.0f);
            saw_buf_data_with_bytes = true;
        } else if (op == gles::OP_UNIFORM_4FV) {
            int32_t loc; uint32_t cnt;
            assert(r.i32(loc) && r.u32(cnt) && loc == 1 && cnt == 1);
            float got[4]{};
            assert(r.readRaw(got, 16));
            assert(got[0] == 1.0f && got[3] == 1.0f);
            saw_uniform_color = true;
        } else if (op == gles::OP_VERTEX_ATTRIB_POINTER) {
            assert(r.skip(21));
            ++vap_count;
        } else {
            assert(false && "unexpected op in test snapshot");
        }
    }
    assert(saw_buf_data_with_bytes);
    assert(saw_uniform_color);
    assert(saw_ubo_bind);
    assert(vap_count == 1);

    // Destroy context preserves shared-group resources until process disconnects (clear())
    std::vector<uint8_t> destroy_batch;
    gles::CmdWriter dw(destroy_batch);
    dw.op(gles::OP_DESTROY_CONTEXT); dw.u32(1);
    tracker.recordBatch(1, destroy_batch.data(), destroy_batch.size());
    assert(tracker.contextCount() == 1);
    tracker.clear();
    assert(tracker.contextCount() == 0);
    std::cout << "[PASS] testStateTrackerBootstrap (batch=" << batch.size()
              << "B -> snapshot=" << snap.size() << "B, vap=" << vap_count << ")\n";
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
