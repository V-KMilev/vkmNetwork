// The suite's hooks: each test logs at Info and up into its own folder, where logText() reads it once flushed, and closed after it, so on Windows its folder can go.

#include "vkm_log/log_file.h"

#include "vkm_test/hooks.h"
#include "vkm_test/scratch.h"

namespace {

void openLog(const Vkm::Test::Case&) {
    Vkm::Log::open(Vkm::Test::logPath(), "VKM-TESTS", Vkm::Log::Level::Info);
}

void closeLog(const Vkm::Test::Case&) {
    Vkm::Log::close();
}

const Vkm::Test::Hooks g_hooks(openLog, Vkm::Log::flush, closeLog);

} // namespace
