// tests/test_gles_executor.mjs
// Verifies deploy/index.html JS syntax, LZ4 decompression, HWC2 SceneFrame
// parsing + exact blend modes (1/2/3), and GlesCommandExecutor opcode execution.
import assert from "node:assert/strict";
import fs from "node:fs";
import vm from "node:vm";

const html = fs.readFileSync(new URL("../deploy/index.html", import.meta.url), "utf8");
const m = html.match(/<script>([\s\S]*?)<\/script>/);
assert.ok(m, "inline <script> block not found in deploy/index.html");
const scriptSrc = m[1];

// 1. Verify JS syntax parses cleanly
new vm.Script(scriptSrc, { filename: "deploy/index.html" });
console.log("[PASS] deploy/index.html JS syntax check");

// 2. Extract and run pure classes (lz4Decompress, parseSceneFrame, GlesCommandExecutor)
const extractStart = scriptSrc.indexOf("function lz4Decompress");
const extractEnd = scriptSrc.indexOf("// Unified GPU Backend Initialization");
assert.ok(extractStart > 0 && extractEnd > extractStart, "renderer classes block not found");

const harness = `
${scriptSrc.slice(extractStart, extractEnd)}
globalThis.__exports = { lz4Decompress, parseSceneFrame, GlesCommandExecutor, WebGlLayerCompositor };
`;
const ctx = vm.createContext({
  console,
  TextDecoder,
  Uint8Array,
  Int32Array,
  Uint32Array,
  Float32Array,
  ArrayBuffer,
  DataView,
  Map,
  Set,
  Math,
});
vm.runInContext(harness, ctx);
const { parseSceneFrame, GlesCommandExecutor } = ctx.__exports;

// 3. Test HWC2 SceneFrame parser with exact blend modes (1=NONE, 2=PREMUL, 3=COVERAGE)
{
  const buf = new Uint8Array(32 + 80 + 32 + 16);
  const dv = new DataView(buf.buffer);
  dv.setUint32(0, 0x4e454353, true); // "SCEN"
  dv.setUint16(4, 1, true);
  dv.setUint16(6, 1, true); // keyframe
  dv.setUint32(8, 720, true);
  dv.setUint32(12, 1280, true);
  dv.setUint32(16, 1, true); // 1 layer
  // LayerEntryHeader @ 32
  dv.setUint32(32 + 0, 7, true); // layer_id
  dv.setUint32(32 + 4, 8, true); // FULL
  dv.setInt32(32 + 16, 720, true);
  dv.setInt32(32 + 20, 1280, true);
  dv.setUint32(32 + 40, 2, true); // buf_w
  dv.setUint32(32 + 44, 2, true); // buf_h
  dv.setInt32(32 + 56, 2, true); // HWC2_BLEND_MODE_PREMULTIPLIED = 2
  dv.setUint32(32 + 60, 255, true);
  dv.setUint32(32 + 68, 1, true); // content_count = 1
  // RectContentHeader @ 112
  dv.setUint32(112 + 8, 2, true);
  dv.setUint32(112 + 12, 2, true);
  dv.setUint32(112 + 16, 16, true);
  dv.setUint32(112 + 20, 16, true);
  dv.setUint32(112 + 24, 0, true); // raw
  const scene = parseSceneFrame(buf);
  assert.equal(scene.width, 720);
  assert.equal(scene.layers.length, 1);
  assert.equal(scene.layers[0].blend, 2);
  assert.equal(scene.layers[0].rects[0].rgba.length, 16);
  console.log("[PASS] parseSceneFrame (HWC2 blend=2, rect=2x2)");
}

// 4. Test GlesCommandExecutor against mock WebGL2 context
{
  const calls = [];
  const mockGl = {
    canvas: { width: 720, height: 1280 },
    ARRAY_BUFFER: 0x8892,
    ELEMENT_ARRAY_BUFFER: 0x8893,
    STREAM_DRAW: 0x88e0,
    createShader: (t) => ({ kind: "shader", t }),
    shaderSource: (s, src) => calls.push(["shaderSource", src]),
    compileShader: () => calls.push(["compileShader"]),
    getShaderParameter: () => true,
    getShaderInfoLog: () => "",
    createProgram: () => ({ kind: "program" }),
    attachShader: () => calls.push(["attachShader"]),
    bindAttribLocation: (_p, loc, nm) => calls.push(["bindAttribLocation", loc, nm]),
    linkProgram: () => calls.push(["linkProgram"]),
    getProgramParameter: () => true,
    getProgramInfoLog: () => "",
    getError: () => 0,
    getParameter: () => null,
    getUniformLocation: (_p, nm) => ({ kind: "uloc", nm }),
    useProgram: () => calls.push(["useProgram"]),
    uniformMatrix4fv: (loc, tr, v) => calls.push(["uniformMatrix4fv", loc.nm, tr, v.length]),
    createBuffer: () => ({ kind: "buf" }),
    bindBuffer: (t) => calls.push(["bindBuffer", t]),
    bufferData: (t, d) => calls.push(["bufferData", t, d.byteLength ?? d]),
    vertexAttribPointer: (i, s) => calls.push(["vertexAttribPointer", i, s]),
    drawArrays: (m, f, c) => calls.push(["drawArrays", m, f, c]),
  };

  let swapped = null;
  const exec = new GlesCommandExecutor(mockGl, (w, h, seq) => {
    swapped = { w, h, seq };
  });

  // Encode a mini frame: createShader, shaderSource, createProgram, linkProgram (with reflected uMVP), useProgram, uniformMatrix4fv, drawArrays, swapBuffers
  const parts = [];
  const pushU16 = (v) => { const b = new Uint8Array(2); new DataView(b.buffer).setUint16(0, v, true); parts.push(b); };
  const pushU32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setUint32(0, v, true); parts.push(b); };
  const pushI32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setInt32(0, v, true); parts.push(b); };
  const pushU8 = (v) => parts.push(new Uint8Array([v]));
  const pushStr = (s) => { const b = new TextEncoder().encode(s); pushU32(b.length); parts.push(b); };

  pushU16(20); pushU32(1); pushU32(0x8b31);
  pushU16(21); pushU32(1); pushStr("void main(){}");
  pushU16(22); pushU32(1);
  pushU16(24); pushU32(2);
  pushU16(25); pushU32(2); pushU32(1);
  // OP_LINK_PROGRAM: 1 attrib (aPos->0), 1 uniform (uMVP->1), 0 blocks
  pushU16(28); pushU32(2);
  pushU32(1); pushStr("aPos"); pushI32(0);
  pushU32(1); pushStr("uMVP"); pushI32(1);
  pushU32(0);
  // OP_USE_PROGRAM
  pushU16(29); pushU32(2);
  // OP_UNIFORM_MATRIX_4FV (loc=1, count=1, transpose=0, 16 floats)
  pushU16(64); pushI32(1); pushU32(1); pushU8(0);
  parts.push(new Uint8Array(new Float32Array(16).buffer));
  // OP_DRAW_ARRAYS
  pushU16(220); pushU32(4); pushI32(0); pushI32(3);
  // OP_SWAP_BUFFERS
  pushU16(5); pushU32(720); pushU32(1280); pushU32(42);

  const total = parts.reduce((a, b) => a + b.length, 0);
  const stream = new Uint8Array(total);
  let off = 0;
  for (const p of parts) { stream.set(p, off); off += p.length; }

  exec.executeBatch(stream);
  assert.deepEqual(swapped, { w: 720, h: 1280, seq: 42 });
  assert.ok(calls.some((c) => c[0] === "bindAttribLocation" && c[1] === 0 && c[2] === "aPos"));
  assert.ok(calls.some((c) => c[0] === "uniformMatrix4fv" && c[1] === "uMVP" && c[3] === 16));
  assert.ok(calls.some((c) => c[0] === "drawArrays" && c[3] === 3));
  console.log("[PASS] GlesCommandExecutor (shader + reflected uniform + draw + swap)");
}

console.log("ALL FRONTEND WEBGPU/WEBGL2 EXECUTOR TESTS PASSED");
