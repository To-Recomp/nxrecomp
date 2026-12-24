// nx-game: a recompiled title with its generated program linked in (built when -DNXRT_GENERATED_DIR is given). Same options as nx-run, without --program.
#include "nxrt/runner.hpp"

int main(int argc, char** argv) { return nxrt::runner_main(argc, argv, &nxrt::nxrt_generated_program()); }
