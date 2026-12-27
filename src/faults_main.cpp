// faults <recording> [records] [every]: damages a real recording in eight ways and reports what the books did.
#include <algorithm>
#include <cstdio>
#include <exception>
#include <string>

#include "faults.hpp"

int main(int argc, char** argv) {
    using namespace feed;
    try {
        if (argc < 2) {
            std::fprintf(stderr, "faults <recording> [records] [every]\n");
            return 2;
        }
        const std::size_t limit = argc > 2 ? std::stoull(argv[2]) : 200'000;
        const std::uint64_t every = argc > 3 ? std::stoull(argv[3]) : 200;
        Reader in(argv[1]);
        std::vector<Recorded> records;
        Header h;
        std::string_view payload;
        while (records.size() < limit && in.next(h, payload) == ReadStatus::record)
            if (h.type <= RecordType::dropped) records.push_back({h, std::string(payload)});
        std::printf("{\"label\":\"injected faults on recorded messages\",\"records\":%zu,\"answer_ms\":300,\"runs\":[", records.size());
        bool first = true, broken = false;
        for (int v = 0; v < venue_count; ++v)
            for (int f = 1; f <= static_cast<int>(Fault::ring_loss); ++f) {
                FaultResult r = run_faults(records, static_cast<Venue>(v), static_cast<Fault>(f), every, 7, 300'000'000);
                std::ranges::sort(r.off_ns);
                const double middle = r.off_ns.empty() ? 0 : static_cast<double>(r.off_ns[r.off_ns.size() / 2]) / 1e6;
                std::printf("%s\n{\"venue\":\"%s\",\"fault\":\"%s\",\"injected\":%llu,\"noticed\":%llu,\"wrong_top\":%llu,\"wrong_deep\":%llu,"
                            "\"compared\":%llu,\"median_off_ms\":%.1f,\"max_off_ms\":%.1f}",
                            first ? "" : ",", venue_names[v], fault_name(static_cast<Fault>(f)), static_cast<unsigned long long>(r.injected),
                            static_cast<unsigned long long>(r.noticed), static_cast<unsigned long long>(r.wrong_top),
                            static_cast<unsigned long long>(r.wrong_deep), static_cast<unsigned long long>(r.compared), middle,
                            r.off_ns.empty() ? 0.0 : static_cast<double>(r.off_ns.back()) / 1e6);
                first = false;
                // A changed digit cannot be seen on venues that publish no checksum. Every other fault must be.
                broken = broken || (r.wrong_top > 0 && static_cast<Fault>(f) != Fault::corrupt);
            }
        std::printf("]}\n");
        return broken ? 1 : 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
