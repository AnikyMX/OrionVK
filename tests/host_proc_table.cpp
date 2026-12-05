// Host check of the glXGetProcAddress perfect hash (no Android needed).
// Build: clang++ -std=c++23 -fno-exceptions -fno-rtti -Isrc -I<gen_dir> tests/host_proc_table.cpp \
//        src/gl/proc_table.cpp -o host_proc_table
// Run:   ./host_proc_table < names.txt   (lines: "<expect 0|1> <name>")
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" void* glXGetProcAddress(const unsigned char* name);
extern "C" void orionvk_trap() { std::abort(); }  // host replacement of src/core/trap.cpp

int main() {
    char line[256]; int bad = 0, n = 0;
    while (std::fgets(line, sizeof line, stdin)) {
        int expect = line[0] - '0';
        char* name = line + 2; name[std::strcspn(name, "\n")] = 0;
        void* p = glXGetProcAddress(reinterpret_cast<const unsigned char*>(name));
        if ((p != nullptr) != (expect == 1)) { std::printf("FAIL %s\n", name); ++bad; }
        ++n;
    }
    std::printf("checked=%d failed=%d\n", n, bad);
    return bad != 0;
}
