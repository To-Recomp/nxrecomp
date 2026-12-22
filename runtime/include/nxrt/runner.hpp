// Process runner: command line, crash diagnostics and the start of a generated program.
//
//   nx-run <exefs> --romfs <dir> [--save <dir>] [--headless] [--log-services] [--trace-svc]
//          [--program <library>]
//
// A generated program is either linked into an executable whose main() calls runner_main() with
// nxrt_generated_program(), or built as a shared library that exports
//   extern "C" const nxrt::GeneratedProgram* nxrt_program_entry();
// which the stock `nx-run` loads with --program.
#pragma once
#include "nxrt/kernel.hpp"

namespace nxrt {

struct RunnerArgs {
    ProcessConfig cfg;
    std::string program;      // shared library (nx-run only)
    bool help = false;
};
// Parse argv (without the program name handling of --program). Returns false with `err` on bad usage.
bool runner_parse(int argc, char** argv, RunnerArgs& out, std::string& err);
const char* runner_usage();

// Load `prog` from cfg.exefs_dir, run to process exit and return the exit code.
int runner_run(const GeneratedProgram& prog, const ProcessConfig& cfg);
// parse + run
int runner_main(int argc, char** argv, const GeneratedProgram* builtin);

// Print where a host fault happened (host address, guest address, thread, last SVC) and exit.
void install_crash_handler(Process* p);

// Default per-title save directory: <user data dir>/nxrecomp/<title id>.
std::string default_save_dir(uint64_t title_id);

} // namespace nxrt
