#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>

#include "utils/exc_utils.h"

// The voting records of validators are in the home folder of the user. A test has a folder of its own: its
// participants have the same keys in each run, and the second run met the records of the first
namespace TestSupport {
    class VotingGuardFolder final {
    public:
        VotingGuardFolder() {
            if (std::getenv(Variable) != nullptr)
                return;
            folder_ = std::filesystem::temp_directory_path()
                      / ("extrachain-voting-guards-" + Utils::generate_random_hex(12));
#ifdef _WIN32
            _putenv_s(Variable, folder_.string().c_str());
#else
            ::setenv(Variable, folder_.c_str(), 1);
#endif
        }

        ~VotingGuardFolder() {
            std::error_code error;
            if (!folder_.empty())
                std::filesystem::remove_all(folder_, error);
        }

        VotingGuardFolder(const VotingGuardFolder&)            = delete;
        VotingGuardFolder& operator=(const VotingGuardFolder&) = delete;

    private:
        static constexpr char Variable[] = "EXTRACHAIN_VOTING_GUARD_DIR";
        std::filesystem::path folder_;
    };

    inline const VotingGuardFolder voting_guard_folder;
} // namespace TestSupport
