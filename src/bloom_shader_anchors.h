#pragma once

#include <string_view>

namespace hyperround {

inline constexpr std::string_view kBloomShaderPrefix = "\n        uniform shader blurTex;";
inline constexpr std::string_view kStockMaskTexDecl = "        uniform shader maskTex; //圆角mask\n";
inline constexpr std::string_view kStockInterpDecls =
    "        uniform float useInterpCorner;\n"
    "        uniform vec4 ltInterpParams;\n"
    "        uniform vec4 rtInterpParams;\n"
    "        uniform vec4 lbInterpParams;\n"
    "        uniform vec4 rbInterpParams;\n";
inline constexpr std::string_view kStockGetMaskAlpha =
    "        half getMaskAlpha(vec2 xy, float radius, vec4 params) {\n"
    "            vec2 uv = 512.0 * mix(vec2(useInterpCorner * (1.0 - params[0])), vec2(1.0), (xy / radius)) + params[1];\n"
    "            vec4 mask = maskTex.eval(uv);\n"
    "            float isSmooth = step(0.5, useInterpCorner);\n"
    "            float maskAlpha = mix(mask.g, mask.r, isSmooth);\n"
    "            return mix(maskAlpha, clamp((maskAlpha - params[2]) / (params[3] - params[2] + 0.0001), 0.0, 1.0),\n"
    "                       useInterpCorner);\n"
    "        }\n";
inline constexpr std::string_view kStockMaskBlock =
    "            if(uIsSmooth == 1){\n"
    "                vec4 interpParams = fragcoord.y < uHalfView.y ?\n"
    "                        (fragcoord.x < uHalfView.x ? ltInterpParams : rtInterpParams) :\n"
    "                        (fragcoord.x < uHalfView.x ? lbInterpParams : rbInterpParams);\n"
    "                float outRadius = originRadius * 1.52866;\n"
    "\n"
    "                outMask = getMaskAlpha(uHalfView - xy, outRadius, interpParams);\n"
    "                half inMask = getMaskAlpha(inLeftRect - xy, max(outRadius - uStrokeWidth, 0.0), interpParams);\n"
    "\n"
    "                if (any(greaterThan(xy, inLeftRect))) {\n"
    "                    inMask = 0.0;\n"
    "                }\n"
    "                strokeAlpha = outMask - inMask;\n"
    "            }else{\n"
    "                float sdf = roundedBoxSDF(xy, uHalfView, originRadius);\n"
    "                outMask = smoothstep(0.0, -1.0, sdf);\n"
    "                strokeAlpha = smoothstep(-uStrokeWidth, -uStrokeWidth + 1.0, sdf);\n"
    "            }";
inline constexpr std::string_view kStockNormalLines =
    "            float sdf = roundedBoxSDF(xy, uHalfView, originRadius);\n"
    "            vec3 n = getNormal(fragcoord, sdf, R);";

inline std::size_t findShaderLine(std::string_view source, std::string_view line,
                                  std::size_t start = 0) {
    if (start > source.size() || line.size() > source.size() - start) {
        return std::string_view::npos;
    }
    const auto indent = line.find_first_not_of(' ');
    if (indent == 0 || indent == std::string_view::npos) {
        return source.find(line, start);
    }
    // Match the token before checking indentation so every space in a shader
    // does not start a full comparison against an indented declaration.
    const auto token = line.substr(indent);
    const auto spaces = line.substr(0, indent);
    for (auto pos = source.find(token, start + indent); pos != std::string_view::npos;
         pos = source.find(token, pos + 1)) {
        if (source.substr(pos - indent, indent) == spaces) {
            return pos - indent;
        }
    }
    return std::string_view::npos;
}

inline bool containsUnique(std::string_view haystack, std::string_view needle) {
    const auto pos = findShaderLine(haystack, needle);
    return pos != std::string_view::npos &&
           findShaderLine(haystack, needle, pos + needle.size()) == std::string_view::npos;
}

inline bool hasCompatibleBloomShaderAnchors(std::string_view shader) {
    return shader.starts_with(kBloomShaderPrefix) &&
           containsUnique(shader, kStockMaskTexDecl) &&
           containsUnique(shader, kStockInterpDecls) &&
           containsUnique(shader, kStockGetMaskAlpha) &&
           containsUnique(shader, kStockMaskBlock) &&
           containsUnique(shader, kStockNormalLines);
}

} // namespace hyperround
