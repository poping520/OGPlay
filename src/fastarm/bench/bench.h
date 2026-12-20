#pragma once

#include <functional>
#include <string>

namespace fastarm::bench {

struct Options {
    bool compare_backends = true;  // false: default backend only
    double seconds = 0.25;         // per timed run
    int repeats = 5;
    std::string filter;  // substring of the benchmark name, or exact names separated by commas
};

// [--quick] [--seconds S] [--repeats N] [name filter]; unknown dash options are ignored.
[[nodiscard]] Options ParseOptions(int argc, const char* const* argv);

// Runs every benchmark on the calling thread, checking each result against a natively computed one.
// Lines are passed to `print` as they are produced. Returns false when any result is wrong.
bool Run(const Options& options, const std::function<void(const std::string&)>& print);

}  // namespace fastarm::bench
