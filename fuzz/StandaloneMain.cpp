// Stand-in for libFuzzer's main when the compiler has none (gcc): runs
// LLVMFuzzerTestOneInput over the given files and directories, then over N random
// mutations of them when -runs=N is given. Not a coverage-guided fuzzer.
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

namespace
{
const std::vector<uint8_t> *running;

// Like libFuzzer's crash-<hash> file: keeps the input that aborted.
void SaveCrash(int)
{
    if (FILE *file = std::fopen("crash-input", "wb"))
    {
        std::fwrite(running->data(), 1, running->size(), file);
        std::fclose(file);
    }
    std::signal(SIGABRT, SIG_DFL);
    std::abort();
}
} // namespace

int main(int argc, char **argv)
{
    namespace fs = std::filesystem;
    using Input = std::vector<uint8_t>;
    std::vector<Input> corpus{Input{}};
    size_t runs = 0;
    for (int i = 1; i < argc; ++i)
    {
        if (!std::strncmp(argv[i], "-runs=", 6))
        {
            runs = std::strtoull(argv[i] + 6, nullptr, 10);
            continue;
        }
        std::vector<fs::path> files;
        if (fs::is_directory(argv[i]))
            for (const auto &entry : fs::directory_iterator(argv[i]))
                files.push_back(entry.path());
        else
            files.push_back(argv[i]);
        for (const auto &file : files)
        {
            std::ifstream in(file, std::ios::binary);
            corpus.emplace_back(std::istreambuf_iterator<char>(in),
                                std::istreambuf_iterator<char>());
        }
    }
    std::signal(SIGABRT, SaveCrash);
    for (const auto &input : corpus)
    {
        running = &input;
        LLVMFuzzerTestOneInput(input.data(), input.size());
    }
    std::mt19937_64 random(1);
    for (size_t run = 0; run < runs; ++run)
    {
        Input input = corpus[random() % corpus.size()];
        for (unsigned edits = random() % 8; edits; --edits)
        {
            const size_t at = input.empty() ? 0 : random() % input.size();
            switch (random() % 4)
            {
            case 0:
                input.insert(input.begin() + at, uint8_t(random()));
                break;
            case 1:
                if (!input.empty())
                    input.erase(input.begin() + at);
                break;
            case 2:
                if (!input.empty())
                    input[at] ^= uint8_t(1u << (random() % 8));
                break;
            default:
                if (!input.empty())
                    input[at] = uint8_t(random());
            }
        }
        if (random() % 16 == 0)
            corpus.push_back(input);
        running = &input;
        LLVMFuzzerTestOneInput(input.data(), input.size());
    }
    std::printf("%zu corpus inputs, %zu mutated runs: ok\n", corpus.size(), runs);
}
