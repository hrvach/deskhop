#include "test.h"

#define CASE(name) TEST(name);
#include "cases.inc"
#undef CASE

int main(int argc, char **argv) {
    CHECK(argc == 2);
    start_device();
#define CASE(name) if (!strcmp(argv[1], #name)) { test_##name(); return EXIT_SUCCESS; }
#include "cases.inc"
    fprintf(stderr, "Unknown test: %s\n", argv[1]);
    return EXIT_FAILURE;
}
