#pragma once
#include "EffectsPolicy.h"

namespace setup {
struct Sample {
    float appPeak{}, outputPeak{}, volume{};
    bool muted{};
    wstring endpoint;
};
enum class Output { Output, Silent, Muted, Unknown };
inline Output classify(const Sample& s) {
    if (s.muted || s.volume <= 0)
        return Output::Muted;
    if (!(s.appPeak > 0.0001f))
        return Output::Unknown;
    // Ignore the sub-precision residue sometimes left by a zero policy gain.
    return s.outputPeak >= 5e-9f ? Output::Output : Output::Silent;
}
template <class Measure> Output inspect(Measure measure, Sample& sample) {
    sample = measure();
    auto state = classify(sample);
    if (state != Output::Silent)
        return state;
    const auto previous = sample.endpoint;
    sample = measure();
    return previous == sample.endpoint ? classify(sample) : Output::Unknown;
}
inline bool approved(const Names& running, const Names& allowed) {
    return std::all_of(running.begin(), running.end(), [&](auto& service) {
        return std::any_of(allowed.begin(), allowed.end(), [&](auto& name) { return same(service, name); });
    });
}

// The SCM supplies stop order. Count an accepted stop before waiting, so even
// a timeout restores that service. Always try every restore and report failures.
template <class Group, class Action> void interrupted(Group& services, Action change) {
    size_t count = 0;
    std::exception_ptr error;
    try {
        for (auto& service : services) {
            service.stop();
            ++count;
            service.awaitStop();
        }
        change();
    } catch (...) {
        error = std::current_exception();
    }
    std::string failures;
    while (count) {
        auto& service = services[--count];
        try {
            service.restore();
        } catch (...) {
            failures += " " + winrt::to_string(service.name) + " (" + diagnostic() + ")";
        }
    }
    if (!failures.empty()) {
        std::string prior;
        if (error)
            try {
                std::rethrow_exception(error);
            } catch (...) {
                prior = diagnostic() + ". ";
            }
        throw std::runtime_error(prior + "Service restore failed:" + failures);
    }
    if (error)
        std::rethrow_exception(error);
}

// Undo failures during mutation before the first restart. Only a failure
// discovered during/after restart needs another interruption to roll back.
template <class Group, class Change, class Verify, class Undo>
void transact(Group& services, Change change, Verify verify, Undo undo) {
    bool applied = false;
    auto compensate = [&](std::string cause) {
        try {
            undo();
        } catch (...) {
            throw std::runtime_error(cause + ". Rollback failed: " + diagnostic());
        }
    };
    try {
        interrupted(services, [&] {
            try {
                change();
                applied = true;
            } catch (...) {
                compensate(diagnostic());
                throw;
            }
        });
        verify();
    } catch (...) {
        if (applied) {
            auto cause = diagnostic();
            bool attempted = false;
            try {
                interrupted(services, [&] {
                    attempted = true;
                    undo();
                });
            } catch (...) {
                auto detail = diagnostic();
                if (!attempted)
                    compensate(cause);
                throw std::runtime_error(cause + ". Rollback interruption failed: " + detail);
            }
        }
        throw;
    }
}
} // namespace setup
