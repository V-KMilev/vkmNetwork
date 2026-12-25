// Each test logs into a folder of its own. The log is closed after the test, so that Windows can delete the folder.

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
