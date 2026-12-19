#include "bench.h"

#include <cstdio>

#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

int main(int argc, char** argv) {
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    const bool ok = fastarm::bench::Run(fastarm::bench::ParseOptions(argc, argv), [](const std::string& line) {
        std::fputs((line + "\n").c_str(), stdout);
        std::fflush(stdout);
    });
    return ok ? 0 : 1;
}
