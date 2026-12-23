#pragma once
// The dev loop's precompiled header (XIBE_MODEL_PCH, the `fast` preset).
//
// What a TU that sees the Model pays for is not reading headers but expanding
// Msg: a variant of ~60 variants of hundreds of messages, its moves and its
// Sendable proofs, again in every file. So this holds the Model, Msg and the
// expansions themselves (clang keeps them: -fpch-instantiate-templates).
// Measured, clang 23, one file: 51 s of CPU and 1.3 GB without it, 8-11 s and
// 0.6 GB with it. The STL alone (xibe_pch.hpp) saves nothing.
//
// Never include this from code: a file must still name what it uses.
#include <nlohmann/json.hpp>
#include <maya/maya.hpp>

#include "xibe/runtime/model.hpp"
#include "xibe/runtime/msg.hpp"
#include "xibe/runtime/cmd.hpp"
#include "xibe/runtime/app/update.hpp"

inline void xibe_pch_warm(xibe::Model& m, xibe::Msg& a) {
    xibe::Msg b{std::move(a)};
    a = std::move(b);
    auto r = xibe::app::update(std::move(m), std::move(a));
    m = std::move(r.first);
}
