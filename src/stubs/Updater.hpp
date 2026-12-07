#pragma once
#include <cstdint>
#include <string>

namespace pipedal
{
    enum class UpdatePolicyT
    {
        ReleaseOnly = 0,
        ReleaseOrBeta = 1,
        Development = 2,
        Disabled = 3
    };

    class UpdateRelease
    {
        bool updateAvailable_ = false;
        std::string upgradeVersion_;            // just the version.
        std::string upgradeVersionDisplayName_; // display name for the version.

    public:
        bool UpdateAvailable() const
        {
            return updateAvailable_;
        }
        const std::string& UpgradeVersion() const
        {
            return upgradeVersion_;
        }
        const std::string& UpgradeVersionDisplayName() const
        {
            return upgradeVersionDisplayName_;
        }
    };

    class UpdateStatus
    {
        bool isValid_ = false;
        std::string errorMessage_;
        int32_t updatePolicy_ = (int32_t)(UpdatePolicyT::ReleaseOrBeta);
        UpdateRelease releaseOnlyRelease_;
        UpdateRelease releaseOrBetaRelease_;
        UpdateRelease devRelease_;

    public:
        bool IsValid() const
        {
            return isValid_;
        }
        const std::string& ErrorMessage() const
        {
            return errorMessage_;
        }
        UpdatePolicyT UpdatePolicy() const
        {
            return (UpdatePolicyT)updatePolicy_;
        }
        const UpdateRelease& ReleaseOnlyRelease() const
        {
            return releaseOnlyRelease_;
        }
        const UpdateRelease& ReleaseOrBetaRelease() const
        {
            return releaseOrBetaRelease_;
        }
        const UpdateRelease& DevRelease() const
        {
            return devRelease_;
        }
    };
} // namespace pipedal
