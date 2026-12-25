// glsl_reflect.h
// -----------------------------------------------------------------------------
// Lightweight, dependency-free GLSL ES 1.00 / 3.00 reflector & WebGL2 sanitizer.
//
// Enables 0ms-RTT local answers on Android for:
//   - glGetUniformLocation / glGetActiveUniform
//   - glGetAttribLocation  / glGetActiveAttrib
//   - glGetUniformBlockIndex / glGetActiveUniformBlockName
//   - glGetProgramiv(GL_ACTIVE_UNIFORMS / GL_ACTIVE_ATTRIBUTES / ...)
//
// The reflected location map is transmitted inside OP_LINK_PROGRAM so the
// browser WebGL2 executor binds attributes before linkProgram() and maps each
// assigned uniform location to gl.getUniformLocation(prog, name) after link.
// -----------------------------------------------------------------------------
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace gles {

// Standard GL type constants (avoid pulling GL headers into host-only tests)
namespace gltype {
constexpr uint32_t kInt = 0x1404;
constexpr uint32_t kUnsignedInt = 0x1405;
constexpr uint32_t kFloat = 0x1406;
constexpr uint32_t kFloatVec2 = 0x8B50;
constexpr uint32_t kFloatVec3 = 0x8B51;
constexpr uint32_t kFloatVec4 = 0x8B52;
constexpr uint32_t kIntVec2 = 0x8B53;
constexpr uint32_t kIntVec3 = 0x8B54;
constexpr uint32_t kIntVec4 = 0x8B55;
constexpr uint32_t kBool = 0x8B56;
constexpr uint32_t kBoolVec2 = 0x8B57;
constexpr uint32_t kBoolVec3 = 0x8B58;
constexpr uint32_t kBoolVec4 = 0x8B59;
constexpr uint32_t kFloatMat2 = 0x8B5A;
constexpr uint32_t kFloatMat3 = 0x8B5B;
constexpr uint32_t kFloatMat4 = 0x8B5C;
constexpr uint32_t kSampler2D = 0x8B5E;
constexpr uint32_t kSampler3D = 0x8B5F;
constexpr uint32_t kSamplerCube = 0x8B60;
constexpr uint32_t kSampler2DShadow = 0x8B62;
constexpr uint32_t kSampler2DArray = 0x8DC1;
constexpr uint32_t kUnsignedIntVec2 = 0x8DC6;
constexpr uint32_t kUnsignedIntVec3 = 0x8DC7;
constexpr uint32_t kUnsignedIntVec4 = 0x8DC8;
constexpr uint32_t kIntSampler2D = 0x8DCA;
constexpr uint32_t kUnsignedIntSampler2D = 0x8DD2;
}  // namespace gltype

struct ReflectedVar {
    std::string name;
    int32_t location = -1;
    uint32_t gl_type = gltype::kFloat;
    int32_t array_size = 1;  // >1 for arrays
    int32_t block_index = -1;
    int32_t offset = -1;
    int32_t array_stride = -1;
    int32_t matrix_stride = -1;
};

struct ReflectedBlock {
    std::string name;
    uint32_t block_index = 0;
    uint32_t binding = 0;
    int32_t data_size = 0;
    bool ref_vert = false;
    bool ref_frag = false;
    std::vector<int32_t> active_uniform_indices;
};

struct ReflectedProgram {
    std::vector<ReflectedVar> attribs;
    std::vector<ReflectedVar> uniforms;          // base declarations for glGetActiveUniform
    std::vector<std::pair<std::string, int32_t>> uniform_bindings;  // exact name -> loc for browser
    std::vector<ReflectedBlock> uniform_blocks;
    std::unordered_map<std::string, int32_t> attrib_loc_map;
    std::unordered_map<std::string, int32_t> uniform_loc_map;
    std::unordered_map<std::string, uint32_t> block_index_map;

    int32_t getAttribLocation(const std::string& name) const {
        auto it = attrib_loc_map.find(name);
        return it == attrib_loc_map.end() ? -1 : it->second;
    }

    int32_t getUniformLocation(const std::string& name) const {
        auto it = uniform_loc_map.find(name);
        if (it != uniform_loc_map.end()) return it->second;
        // GLES allows querying "uArr" or "uArr[0]" interchangeably.
        auto it0 = uniform_loc_map.find(name + "[0]");
        if (it0 != uniform_loc_map.end()) return it0->second;
        if (name.size() > 3 && name.compare(name.size() - 3, 3, "[0]") == 0) {
            auto itb = uniform_loc_map.find(name.substr(0, name.size() - 3));
            if (itb != uniform_loc_map.end()) return itb->second;
        }
        return -1;
    }

    uint32_t getUniformBlockIndex(const std::string& name) const {
        auto it = block_index_map.find(name);
        return it == block_index_map.end() ? 0xFFFFFFFFu : it->second;
    }
};

namespace detail {

inline uint32_t glslTypeToEnum(const std::string& t) {
    if (t == "float") return gltype::kFloat;
    if (t == "vec2") return gltype::kFloatVec2;
    if (t == "vec3") return gltype::kFloatVec3;
    if (t == "vec4") return gltype::kFloatVec4;
    if (t == "int") return gltype::kInt;
    if (t == "ivec2") return gltype::kIntVec2;
    if (t == "ivec3") return gltype::kIntVec3;
    if (t == "ivec4") return gltype::kIntVec4;
    if (t == "uint") return gltype::kUnsignedInt;
    if (t == "uvec2") return gltype::kUnsignedIntVec2;
    if (t == "uvec3") return gltype::kUnsignedIntVec3;
    if (t == "uvec4") return gltype::kUnsignedIntVec4;
    if (t == "bool") return gltype::kBool;
    if (t == "bvec2") return gltype::kBoolVec2;
    if (t == "bvec3") return gltype::kBoolVec3;
    if (t == "bvec4") return gltype::kBoolVec4;
    if (t == "mat2") return gltype::kFloatMat2;
    if (t == "mat3") return gltype::kFloatMat3;
    if (t == "mat4") return gltype::kFloatMat4;
    if (t == "sampler2D" || t == "samplerExternalOES") return gltype::kSampler2D;
    if (t == "sampler3D") return gltype::kSampler3D;
    if (t == "samplerCube") return gltype::kSamplerCube;
    if (t == "sampler2DShadow") return gltype::kSampler2DShadow;
    if (t == "sampler2DArray") return gltype::kSampler2DArray;
    if (t == "isampler2D") return gltype::kIntSampler2D;
    if (t == "usampler2D") return gltype::kUnsignedIntSampler2D;
    return gltype::kFloat;
}

inline std::string stripComments(const std::string& src) {
    std::string out;
    out.reserve(src.size());
    const size_t n = src.size();
    for (size_t i = 0; i < n; ) {
        if (i + 1 < n && src[i] == '/' && src[i + 1] == '/') {
            i += 2;
            while (i < n && src[i] != '\n') ++i;
        } else if (i + 1 < n && src[i] == '/' && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') out.push_back('\n');
                ++i;
            }
            if (i + 1 < n) i += 2;
            out.push_back(' ');
        } else {
            out.push_back(src[i++]);
        }
    }
    return out;
}

inline std::vector<std::string> tokenize(const std::string& src) {
    std::vector<std::string> toks;
    const size_t n = src.size();
    size_t i = 0;
    while (i < n) {
        if (std::isspace(static_cast<unsigned char>(src[i]))) {
            ++i;
            continue;
        }
        // Skip preprocessor lines (#version, #extension, #define, etc.)
        if (src[i] == '#') {
            while (i < n && src[i] != '\n') {
                if (src[i] == '\\' && i + 1 < n && src[i + 1] == '\n') i += 2;
                else ++i;
            }
            continue;
        }
        if (std::isalpha(static_cast<unsigned char>(src[i])) || src[i] == '_') {
            size_t start = i;
            while (i < n && (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '_')) ++i;
            toks.push_back(src.substr(start, i - start));
        } else if (std::isdigit(static_cast<unsigned char>(src[i]))) {
            size_t start = i;
            while (i < n && (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '.')) ++i;
            toks.push_back(src.substr(start, i - start));
        } else {
            toks.emplace_back(1, src[i++]);
        }
    }
    return toks;
}

struct PreprocTables {
    std::unordered_map<std::string, int> int_defs;
    std::unordered_map<std::string, std::string> token_macros;
};

inline PreprocTables parsePreprocessorMacros(const std::string& src) {
    PreprocTables out;
    std::unordered_map<std::string, std::string> all_defs;
    // Track simple #if / #ifdef / #ifndef / #else / #endif active state
    std::vector<std::pair<bool, bool>> stack;  // (parent_active, cur_active)
    auto isActive = [&]() -> bool {
        return stack.empty() ? true : (stack.back().first && stack.back().second);
    };

    size_t i = 0;
    const size_t n = src.size();
    while (i < n) {
        size_t eol = src.find('\n', i);
        if (eol == std::string::npos) eol = n;
        std::string line = src.substr(i, eol - i);
        i = eol + 1;

        size_t p = 0;
        while (p < line.size() && std::isspace(static_cast<unsigned char>(line[p]))) ++p;
        if (p >= line.size() || line[p] != '#') continue;
        ++p;
        while (p < line.size() && std::isspace(static_cast<unsigned char>(line[p]))) ++p;
        size_t ds = p;
        while (p < line.size() && (std::isalnum(static_cast<unsigned char>(line[p])) || line[p] == '_')) ++p;
        std::string dir = line.substr(ds, p - ds);
        while (p < line.size() && std::isspace(static_cast<unsigned char>(line[p]))) ++p;

        if (dir == "ifdef" || dir == "ifndef" || dir == "if") {
            bool parent = isActive();
            bool cond = true;
            if (parent) {
                size_t ns = p;
                while (p < line.size() && (std::isalnum(static_cast<unsigned char>(line[p])) || line[p] == '_')) ++p;
                std::string tok = line.substr(ns, p - ns);
                if (dir == "ifdef") {
                    cond = (all_defs.find(tok) != all_defs.end());
                } else if (dir == "ifndef") {
                    cond = (all_defs.find(tok) == all_defs.end());
                } else {
                    if (!tok.empty() && std::isdigit(static_cast<unsigned char>(tok[0]))) {
                        cond = (std::atoi(tok.c_str()) != 0);
                    } else if (!tok.empty()) {
                        auto it = all_defs.find(tok);
                        if (it != all_defs.end() && !it->second.empty() &&
                            std::isdigit(static_cast<unsigned char>(it->second[0]))) {
                            cond = (std::atoi(it->second.c_str()) != 0);
                        }
                    }
                }
            }
            stack.push_back({parent, cond});
            continue;
        }
        if (dir == "else") {
            if (!stack.empty()) stack.back().second = !stack.back().second;
            continue;
        }
        if (dir == "endif") {
            if (!stack.empty()) stack.pop_back();
            continue;
        }
        if (dir != "define" || !isActive()) continue;

        size_t ns = p;
        while (p < line.size() && (std::isalnum(static_cast<unsigned char>(line[p])) || line[p] == '_')) ++p;
        if (p == ns) continue;
        std::string name = line.substr(ns, p - ns);
        // Skip function-like macros: #define FOO(x) ...
        if (p < line.size() && line[p] == '(') continue;
        while (p < line.size() && std::isspace(static_cast<unsigned char>(line[p]))) ++p;
        size_t vs = p;
        size_t ve = line.size();
        while (ve > vs && std::isspace(static_cast<unsigned char>(line[ve - 1]))) --ve;
        std::string val = line.substr(vs, ve - vs);
        all_defs[name] = val;

        if (!val.empty() && std::isdigit(static_cast<unsigned char>(val[0]))) {
            int iv = std::atoi(val.c_str());
            if (iv > 0 && iv <= 4096) out.int_defs[name] = iv;
        } else if (val == "in" || val == "attribute" || val == "out" || val == "uniform") {
            out.token_macros[name] = val;
        }
    }
    return out;
}

inline bool isQualifier(const std::string& t) {
    return t == "lowp" || t == "mediump" || t == "highp" ||
           t == "flat" || t == "smooth" || t == "centroid" ||
           t == "const" || t == "invariant" ||
           t == "UNITY_UNIFORM" || t == "UNITY_NO_LINEAR_COLORSPACE";
}

inline bool isKnownGlslType(const std::string& t) {
    return t == "float" || t == "vec2" || t == "vec3" || t == "vec4" ||
           t == "int" || t == "ivec2" || t == "ivec3" || t == "ivec4" ||
           t == "uint" || t == "uvec2" || t == "uvec3" || t == "uvec4" ||
           t == "bool" || t == "bvec2" || t == "bvec3" || t == "bvec4" ||
           t == "mat2" || t == "mat3" || t == "mat4" ||
           t == "sampler2D" || t == "samplerExternalOES" || t == "sampler3D" ||
           t == "samplerCube" || t == "sampler2DShadow" || t == "sampler2DArray" ||
           t == "isampler2D" || t == "usampler2D";
}

struct StructField {
    std::string type;
    std::string name;
    int array_size = 1;
};

struct BlockDecl {
    std::string name;
    std::vector<StructField> fields;
};

struct ShaderDecls {
    std::vector<ReflectedVar> attribs;
    struct UniformDecl {
        std::string type;
        std::string name;
        int array_size = 1;
    };
    std::vector<UniformDecl> uniforms;
    std::vector<BlockDecl> blocks;
    std::unordered_map<std::string, std::vector<StructField>> structs;
};

inline int parseArrayDim(const std::vector<std::string>& toks, size_t& idx,
                         const std::unordered_map<std::string, int>& defs) {
    if (idx >= toks.size() || toks[idx] != "[") return 1;
    ++idx;  // skip '['
    int dim = 1;
    if (idx < toks.size() && toks[idx] != "]") {
        const std::string& s = toks[idx];
        if (std::isdigit(static_cast<unsigned char>(s[0]))) {
            dim = std::max(1, std::atoi(s.c_str()));
        } else {
            auto it = defs.find(s);
            if (it != defs.end()) dim = it->second;
        }
        while (idx < toks.size() && toks[idx] != "]") ++idx;
    }
    if (idx < toks.size() && toks[idx] == "]") ++idx;
    return std::min(dim, 1024);
}

inline ShaderDecls parseShaderDecls(const std::string& raw_src, bool is_vertex) {
    ShaderDecls out;
    std::string clean = stripComments(raw_src);
    auto pre = parsePreprocessorMacros(clean);
    const auto& defs = pre.int_defs;
    auto toks = tokenize(clean);
    if (!pre.token_macros.empty()) {
        for (auto& tk : toks) {
            auto it = pre.token_macros.find(tk);
            if (it != pre.token_macros.end()) tk = it->second;
        }
    }
    const size_t n = toks.size();
    int brace_depth = 0;

    for (size_t i = 0; i < n; ) {
        if (toks[i] == "{") { ++brace_depth; ++i; continue; }
        if (toks[i] == "}") { if (brace_depth > 0) --brace_depth; ++i; continue; }
        if (brace_depth != 0) { ++i; continue; }

        // Parse struct definitions at global scope: struct Name { ... };
        if (toks[i] == "struct" && i + 2 < n && toks[i + 2] == "{") {
            std::string sname = toks[i + 1];
            i += 3;
            std::vector<StructField> fields;
            while (i < n && toks[i] != "}") {
                while (i < n && isQualifier(toks[i])) ++i;
                if (i >= n || toks[i] == "}") break;
                std::string ftype = toks[i++];
                while (i < n && toks[i] != ";" && toks[i] != "}") {
                    if (toks[i] == ",") { ++i; continue; }
                    std::string fname = toks[i++];
                    int arr = parseArrayDim(toks, i, defs);
                    fields.push_back({ftype, fname, arr});
                }
                if (i < n && toks[i] == ";") ++i;
            }
            if (i < n && toks[i] == "}") ++i;
            if (i < n && toks[i] == ";") ++i;
            out.structs[sname] = std::move(fields);
            continue;
        }

        // Optional layout(...) prefix
        int layout_loc = -1;
        if (toks[i] == "layout" && i + 1 < n && toks[i + 1] == "(") {
            i += 2;
            while (i < n && toks[i] != ")") {
                if (toks[i] == "location" && i + 2 < n && toks[i + 1] == "=") {
                    layout_loc = std::atoi(toks[i + 2].c_str());
                    i += 3;
                } else {
                    ++i;
                }
            }
            if (i < n && toks[i] == ")") ++i;
        }

        if (i >= n) break;

        // Vertex attribute: `attribute ...` or `in ...` (vertex shader global scope)
        if (is_vertex && (toks[i] == "attribute" || toks[i] == "in")) {
            ++i;
            while (i < n && isQualifier(toks[i])) ++i;
            if (i + 1 < n) {
                std::string vtype = toks[i++];
                std::string vname = toks[i++];
                int arr = parseArrayDim(toks, i, defs);
                if (vname != ";" && vname != "{") {
                    out.attribs.push_back({vname, layout_loc, glslTypeToEnum(vtype), arr});
                }
            }
            while (i < n && toks[i] != ";") ++i;
            if (i < n) ++i;
            continue;
        }

        // Uniform or Uniform Block
        if (toks[i] == "uniform") {
            ++i;
            while (i < n && isQualifier(toks[i])) ++i;
            if (i >= n) break;
            std::string first = toks[i++];
            // Check for Uniform Block: `uniform BlockName { ... } [inst];`
            if (i < n && toks[i] == "{") {
                ++i;  // skip '{'
                BlockDecl bd;
                bd.name = first;
                int depth = 1;
                while (i < n && depth > 0) {
                    if (toks[i] == "{") { ++depth; ++i; continue; }
                    if (toks[i] == "}") { --depth; ++i; continue; }
                    if (depth > 1) { ++i; continue; }
                    while (i < n && isQualifier(toks[i])) ++i;
                    if (i >= n || toks[i] == "}") continue;
                    // Skip optional layout(...) inside block
                    if (toks[i] == "layout" && i + 1 < n && toks[i + 1] == "(") {
                        i += 2;
                        while (i < n && toks[i] != ")") ++i;
                        if (i < n && toks[i] == ")") ++i;
                        while (i < n && isQualifier(toks[i])) ++i;
                        if (i >= n || toks[i] == "}") continue;
                    }
                    // Skip any empty-macro prefix (e.g. UNITY_UNIFORM) before precision/type
                    while (i + 1 < n && !isKnownGlslType(toks[i]) &&
                           (isQualifier(toks[i]) || isQualifier(toks[i + 1]) || isKnownGlslType(toks[i + 1]))) {
                        ++i;
                    }
                    if (i >= n || toks[i] == "}") continue;
                    std::string ftype = toks[i++];
                    while (i < n && toks[i] != ";" && toks[i] != "}") {
                        if (toks[i] == ",") { ++i; continue; }
                        std::string fname = toks[i++];
                        int arr = parseArrayDim(toks, i, defs);
                        if (!fname.empty() && fname != ";") {
                            bd.fields.push_back({ftype, fname, arr});
                        }
                    }
                    if (i < n && toks[i] == ";") ++i;
                }
                while (i < n && toks[i] != ";") ++i;
                if (i < n) ++i;
                out.blocks.push_back(std::move(bd));
                continue;
            }
            // Regular uniform declaration(s): `uniform type a, b[4];`
            while (i < n && toks[i] != ";") {
                if (toks[i] == ",") { ++i; continue; }
                std::string uname = toks[i++];
                int arr = parseArrayDim(toks, i, defs);
                // Skip initializer `= ...`
                if (i < n && toks[i] == "=") {
                    int paren = 0;
                    while (i < n && (paren > 0 || (toks[i] != "," && toks[i] != ";"))) {
                        if (toks[i] == "(") ++paren;
                        else if (toks[i] == ")" && paren > 0) --paren;
                        ++i;
                    }
                }
                if (!uname.empty() && uname != ";") {
                    out.uniforms.push_back({first, uname, arr});
                }
            }
            if (i < n && toks[i] == ";") ++i;
            continue;
        }

        ++i;
    }

    return out;
}

inline void expandUniform(
    const std::string& type,
    const std::string& prefix,
    int array_size,
    const std::unordered_map<std::string, std::vector<StructField>>& structs,
    int32_t& next_loc,
    ReflectedProgram& prog,
    std::set<std::string>& seen_uniforms,
    int depth = 0) {
    if (depth > 4) return;
    auto sit = structs.find(type);
    if (sit != structs.end()) {
        if (array_size > 1) {
            for (int i = 0; i < array_size; ++i) {
                for (const auto& f : sit->second) {
                    expandUniform(f.type, prefix + "[" + std::to_string(i) + "]." + f.name,
                                  f.array_size, structs, next_loc, prog, seen_uniforms, depth + 1);
                }
            }
        } else {
            for (const auto& f : sit->second) {
                expandUniform(f.type, prefix + "." + f.name, f.array_size, structs, next_loc, prog,
                              seen_uniforms, depth + 1);
            }
        }
        return;
    }

    if (!seen_uniforms.insert(prefix).second) return;

    const int32_t base_loc = next_loc;
    const uint32_t gl_t = glslTypeToEnum(type);
    prog.uniforms.push_back({prefix, base_loc, gl_t, array_size});

    if (array_size > 1) {
        prog.uniform_loc_map[prefix] = base_loc;
        for (int i = 0; i < array_size; ++i) {
            std::string elem = prefix + "[" + std::to_string(i) + "]";
            prog.uniform_loc_map[elem] = base_loc + i;
            prog.uniform_bindings.emplace_back(elem, base_loc + i);
        }
        next_loc += array_size;
    } else {
        prog.uniform_loc_map[prefix] = base_loc;
        prog.uniform_bindings.emplace_back(prefix, base_loc);
        next_loc += 1;
    }
}

}  // namespace detail

// Sanitize GLSL ES shader source for strict WebGL2 compatibility.
inline std::string sanitizeGlslForWebGL2(const std::string& src, bool is_fragment) {
    if (src.empty()) return src;
    std::string out = src;

    // Strip any UTF-8 BOM
    if (out.size() >= 3 && static_cast<uint8_t>(out[0]) == 0xEF &&
        static_cast<uint8_t>(out[1]) == 0xBB && static_cast<uint8_t>(out[2]) == 0xBF) {
        out.erase(0, 3);
    }

    // Rewrite GL_OES_EGL_image_external to standard sampler2D so WebGL2 compiles it
    size_t pos = 0;
    while ((pos = out.find("samplerExternalOES", pos)) != std::string::npos) {
        out.replace(pos, 18, "sampler2D");
        pos += 9;
    }
    pos = 0;
    while ((pos = out.find("GL_OES_EGL_image_external", pos)) != std::string::npos) {
        size_t line_start = out.rfind('\n', pos);
        line_start = (line_start == std::string::npos) ? 0 : line_start + 1;
        size_t line_end = out.find('\n', pos);
        if (line_end == std::string::npos) line_end = out.size();
        out.replace(line_start, line_end - line_start, "// stripped GL_OES_EGL_image_external");
        pos = line_start + 36;
    }

    // Ensure fragment shader has a default float precision if none declared
    if (is_fragment && out.find("precision ") == std::string::npos) {
        size_t insert_pos = 0;
        size_t vpos = out.find("#version");
        if (vpos != std::string::npos) {
            size_t eol = out.find('\n', vpos);
            insert_pos = (eol == std::string::npos) ? out.size() : eol + 1;
        }
        out.insert(insert_pos, "precision mediump float;\n");
    }

    return out;
}

// Reflect vertex + fragment shaders into deterministic attribute/uniform/UBO tables.
inline ReflectedProgram reflectProgram(
    const std::string& vert_src,
    const std::string& frag_src,
    const std::unordered_map<std::string, uint32_t>& explicit_attrib_bindings) {
    ReflectedProgram prog;
    auto vdecl = detail::parseShaderDecls(vert_src, true);
    auto fdecl = detail::parseShaderDecls(frag_src, false);

    // Merge struct definitions from both stages
    auto all_structs = vdecl.structs;
    for (const auto& kv : fdecl.structs) all_structs[kv.first] = kv.second;

    // 1. Assign vertex attribute locations (respecting layout(location) and glBindAttribLocation)
    std::set<int32_t> used_attrib_locs;
    for (auto& a : vdecl.attribs) {
        if (a.location >= 0) {
            used_attrib_locs.insert(a.location);
        } else {
            auto it = explicit_attrib_bindings.find(a.name);
            if (it != explicit_attrib_bindings.end()) {
                a.location = static_cast<int32_t>(it->second);
                used_attrib_locs.insert(a.location);
            }
        }
    }
    int32_t next_attrib = 0;
    for (auto& a : vdecl.attribs) {
        if (a.location < 0) {
            while (used_attrib_locs.count(next_attrib)) ++next_attrib;
            a.location = next_attrib++;
            used_attrib_locs.insert(a.location);
        }
        prog.attrib_loc_map[a.name] = a.location;
        prog.attribs.push_back(a);
    }

    // 2. Assign uniform locations (1-based so 0 is never confused with uninitialized)
    int32_t next_uniform_loc = 1;
    std::set<std::string> seen_uniforms;
    for (const auto& u : vdecl.uniforms) {
        detail::expandUniform(u.type, u.name, u.array_size, all_structs, next_uniform_loc, prog,
                              seen_uniforms);
    }
    for (const auto& u : fdecl.uniforms) {
        detail::expandUniform(u.type, u.name, u.array_size, all_structs, next_uniform_loc, prog,
                              seen_uniforms);
    }

    // 3. Assign uniform block indices and compute std140 layout for UBO queries
    auto std140Layout = [](uint32_t gl_t, int arr, int& align, int& elem_size,
                           int& arr_stride, int& mat_stride) {
        align = 4; elem_size = 4; mat_stride = 0;
        switch (gl_t) {
            case gltype::kFloat: case gltype::kInt: case gltype::kUnsignedInt: case gltype::kBool:
                align = 4; elem_size = 4; break;
            case gltype::kFloatVec2: case gltype::kIntVec2: case gltype::kUnsignedIntVec2: case gltype::kBoolVec2:
                align = 8; elem_size = 8; break;
            case gltype::kFloatVec3: case gltype::kIntVec3: case gltype::kUnsignedIntVec3: case gltype::kBoolVec3:
                align = 16; elem_size = 12; break;
            case gltype::kFloatVec4: case gltype::kIntVec4: case gltype::kUnsignedIntVec4: case gltype::kBoolVec4:
                align = 16; elem_size = 16; break;
            case gltype::kFloatMat2:
                align = 16; elem_size = 32; mat_stride = 16; break;
            case gltype::kFloatMat3:
                align = 16; elem_size = 48; mat_stride = 16; break;
            case gltype::kFloatMat4:
                align = 16; elem_size = 64; mat_stride = 16; break;
            default:
                align = 16; elem_size = 16; break;
        }
        if (arr > 1) {
            align = 16;
            arr_stride = (elem_size + 15) & ~15;
        } else {
            arr_stride = 0;
        }
    };

    auto addBlock = [&](const detail::BlockDecl& bd, bool is_vert) {
        auto existing = prog.block_index_map.find(bd.name);
        if (existing != prog.block_index_map.end()) {
            auto& blk = prog.uniform_blocks[existing->second];
            if (is_vert) blk.ref_vert = true;
            else blk.ref_frag = true;
            return;
        }
        const uint32_t bidx = static_cast<uint32_t>(prog.uniform_blocks.size());
        prog.block_index_map[bd.name] = bidx;
        ReflectedBlock blk;
        blk.name = bd.name;
        blk.block_index = bidx;
        blk.ref_vert = is_vert;
        blk.ref_frag = !is_vert;
        int cur_off = 0;
        for (const auto& f : bd.fields) {
            uint32_t gl_t = detail::glslTypeToEnum(f.type);
            int align = 16, elem_sz = 16, arr_stride = 0, mat_stride = 0;
            std140Layout(gl_t, f.array_size, align, elem_sz, arr_stride, mat_stride);
            cur_off = (cur_off + align - 1) & ~(align - 1);
            ReflectedVar rv;
            rv.name = (f.array_size > 1) ? (f.name + "[0]") : f.name;
            rv.location = -1;  // UBO members do not have default-block locations
            rv.gl_type = gl_t;
            rv.array_size = f.array_size;
            rv.block_index = static_cast<int32_t>(bidx);
            rv.offset = cur_off;
            rv.array_stride = arr_stride;
            rv.matrix_stride = mat_stride;
            int32_t uidx = static_cast<int32_t>(prog.uniforms.size());
            prog.uniforms.push_back(std::move(rv));
            blk.active_uniform_indices.push_back(uidx);
            cur_off += (f.array_size > 1) ? (arr_stride * f.array_size) : elem_sz;
        }
        blk.data_size = (cur_off + 15) & ~15;
        prog.uniform_blocks.push_back(std::move(blk));
    };

    for (const auto& b : vdecl.blocks) addBlock(b, true);
    for (const auto& b : fdecl.blocks) addBlock(b, false);

    return prog;
}

}  // namespace gles
