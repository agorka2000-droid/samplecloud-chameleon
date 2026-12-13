// PreviewJob with a real synth: the renders an upload makes (the preview, then a long note), each
// from a fresh instance with the preset file applied, one after another, driven by Tick as
// Chameleon's main thread drives it.
//
//   preview-job-test <module.clap> <preset file>

#include "preview_job.h"

#include <chrono>
#include <cstdio>
#include <thread>

using namespace scc;

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: preview-job-test <module.clap> <preset file>\n");
        return 2;
    }
    std::string error;
    auto classes = host::DescribeModule(host::Format::Clap, argv[1], error);
    const host::PluginDesc* desc = nullptr;
    for (const auto& c : classes)
        if (c.instrument)
        {
            desc = &c;
            break;
        }
    if (!desc)
    {
        std::fprintf(stderr, "no instrument in %s: %s\n", argv[1], error.c_str());
        return 1;
    }

    PreviewJob job;
    std::vector<PreviewJob::Spec> specs = {{"preview", "chord", 48}, {"note", "note", 48}};
    if (!job.Start(*desc, argv[2], specs, PreviewJob::kRate, error))
    {
        std::fprintf(stderr, "start: %s\n", error.c_str());
        return 1;
    }
    std::optional<PreviewJob::Result> result;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    while (!result && std::chrono::steady_clock::now() < until)
    {
        job.Tick();
        result = job.Take();
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    if (!result)
    {
        std::fprintf(stderr, "the job did not end\n");
        return 1;
    }
    int failures = 0;
    if (!result->error.empty())
    {
        std::fprintf(stderr, "error: %s\n", result->error.c_str());
        return 1;
    }
    if (result->renders.size() != 2)
    {
        std::fprintf(stderr, "%zu renders, expected 2\n", result->renders.size());
        return 1;
    }
    for (const auto& r : result->renders)
    {
        std::printf("%s: %s at %d, %.2f s, %zu bytes, silent=%d%s%s\n", r.spec.name.c_str(), r.spec.phrase.c_str(), r.spec.root, r.seconds,
                    r.wav.size(), int(r.silent), r.error.empty() ? "" : ", error: ", r.error.c_str());
        if (!r.error.empty() || r.silent || r.wav.empty()) ++failures;
    }
    // chord: 4 s held + up to 2 s of tail; note: 3 s held + up to 2 s of tail
    const auto& preview = result->renders[0];
    const auto& note = result->renders[1];
    if (preview.spec.name != "preview" || preview.seconds < 4.0 || preview.seconds > 6.1) ++failures;
    if (note.spec.name != "note" || note.seconds < 3.0 || note.seconds > 5.1) ++failures;
    if (job.Running()) ++failures;
    std::printf(failures ? "preview job: FAILED\n" : "preview job: all checks passed\n");
    return failures ? 1 : 0;
}
