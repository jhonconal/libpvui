#include "pvu/pvu.hpp"

#include <chrono>
#include <iostream>
#include <thread>
#include <unistd.h>

int main()
{
    pvu::Session session("CppNdjsonDemo", 40);

    uint64_t lid = 0;
    if (pvu_sink_ndjson_attach_fd(session.native_handle(), STDOUT_FILENO, &lid) != PVU_OK) {
        std::cerr << "Failed to attach NDJSON sink\n";
        return 1;
    }

    {
        pvu::ScopedTask task(session.add_item("model.bin", 5ULL * 1024ULL * 1024ULL));
        for (int i = 0; i < 5; ++i) {
            task.item().advance(1024ULL * 1024ULL);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
    }

    session.finish();
    return 0;
}
