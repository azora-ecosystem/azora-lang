// One running interpreter. The initial IR supplies immutable call signatures,
// globals and type tables. Only the bodies used by new calls can change.
#pragma once

#include "ir/ir.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace azora {

class HotReload {
public:
    using Program = std::shared_ptr<const IrProgram>;
    explicit HotReload(Program initial) : initial(std::move(initial)) {}

    static std::optional<std::string> check(const IrProgram& initial, const IrProgram& next, bool declarationsMatch);

    /** Publish the whole candidate, or leave dispatch untouched and return a restart reason. */
    std::optional<std::string> replace(Program candidate, bool declarationsMatch = true);

    /** Take the body and its lifetime together. No lock is held while executing it. */
    const IrFunction& resolve(const IrFunction& original, Program& owner) const;
    std::atomic<bool> stopping{false};

private:
    Program initial;
    mutable std::mutex lock;
    Program current;
    std::unordered_map<std::string, const IrFunction*> functions;
};

}  // namespace azora
