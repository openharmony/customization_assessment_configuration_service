/*
 * Copyright (c) 2026 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "assessment_utils.h"

#include <random>
#include <cerrno>
#include <chrono>

#include <sys/random.h>
#include "accesstoken_kit.h"
#include "ipc_skeleton.h"
#include "hilog_tag_wrapper.h"
#include "syspara/parameters.h"
#include "system_ability_definition.h"
#include "if_system_ability_manager.h"
#include "iservice_registry.h"
#include "bundle_mgr_interface.h"

namespace OHOS {
namespace AAFwk {

static bool SecureRandomBytes(void* buf, size_t len)
{
    auto* p = static_cast<unsigned char*>(buf);
    size_t done = 0;
    while (done < len) {
        ssize_t n = getrandom(p + done, len - done, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

static bool SecureRandomBelow(size_t* out, size_t n)
{
    if (n == 0) {
        return false;
    }
    const uint64_t range = uint64_t{1} << 32;
    const uint64_t limit = range - range % n;
    uint32_t r;
    do {
        if (!SecureRandomBytes(&r, sizeof(r))) {
            return false;
        }
    } while (r >= limit);
    *out = r % n;
    return true;
}

std::string AssessmentServiceUtils::GenerateRandomString(size_t length)
{
    const std::string chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz"
        "0123456789";

    std::string result;
    result.reserve(length);

    for (size_t i = 0; i < length; i++) {
        size_t idx = 0;
        if (!SecureRandomBelow(&idx, chars.size())) {
            return result;
        }
        char c = chars[idx];
        result += c;
    }

    return result;
}

uint32_t AssessmentServiceUtils::GenerateRandomExamId()
{
    uint32_t result = 0;
    ssize_t ret = getrandom(&result, sizeof(result), GRND_NONBLOCK);
    if (ret != sizeof(result)) {
        TAG_LOGE(AAFwkTag::DEFAULT, "GenerateRandomExamId failed, ret=%{public}zd, errno=%{public}d", ret, errno);
        return 0;
    }
    return result;
}

uint64_t AssessmentServiceUtils::GetCurrentAssessmentTimeStamp()
{
    auto currentTimeStamp = std::chrono::system_clock::now().time_since_epoch();
    auto currentTimeStampInMs = std::chrono::duration_cast<std::chrono::milliseconds>(currentTimeStamp).count();
    return currentTimeStampInMs;
}

bool AssessmentServiceUtils::VerifyCallingPermission(
    const std::string &permissionName, const uint32_t specifyTokenId)
{
    TAG_LOGD(AAFwkTag::DEFAULT, "permission %{public}s, specifyTokenId: %{public}u",
        permissionName.c_str(), specifyTokenId);
    auto callerToken = specifyTokenId == 0 ? IPCSkeleton::GetCallingTokenID() : specifyTokenId;
    TAG_LOGD(AAFwkTag::DEFAULT, "Token: %{public}u", callerToken);
    int32_t ret = Security::AccessToken::AccessTokenKit::VerifyAccessToken(callerToken, permissionName, false);
    if (ret != Security::AccessToken::PermissionState::PERMISSION_GRANTED) {
        TAG_LOGW(AAFwkTag::DEFAULT, "%{public}s: PERMISSION_DENIED", permissionName.c_str());
        return false;
    }
    TAG_LOGD(AAFwkTag::DEFAULT, "verify Token success");
    return true;
}

const std::string& AssessmentServiceUtils::GetDeviceType()
{
    static const std::string deviceType = OHOS::system::GetParameter("const.product.devicetype", "");
    return deviceType;
}

bool AssessmentServiceUtils::CheckDeviceTypeSupported()
{
    const std::string& deviceType = GetDeviceType();
    if (deviceType == "2in1" || deviceType == "phone" || deviceType == "tablet") {
        return true;
    }
    TAG_LOGI(AAFwkTag::DEFAULT, "assessment not supported device_type: %{public}s", deviceType.c_str());
    return false;
}

bool AssessmentServiceUtils::IsSystemDialogAvailable(
    const std::string &bundleName, const std::string &abilityName)
{
    auto systemAbilityManager =
        SystemAbilityManagerClient::GetInstance().GetSystemAbilityManager();
    if (!systemAbilityManager) {
        return false;
    }
    sptr<IRemoteObject> remoteObject =
        systemAbilityManager->GetSystemAbility(OHOS::BUNDLE_MGR_SERVICE_SYS_ABILITY_ID);
    if (!remoteObject) {
        return false;
    }

    sptr<OHOS::AppExecFwk::IBundleMgr> proxy = iface_cast<OHOS::AppExecFwk::IBundleMgr>(remoteObject);
    if (proxy == nullptr) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "fetch bundleProxy fail");
        return false;
    }

    OHOS::AAFwk::Want want;
    want.SetElementName(bundleName, abilityName);
    std::vector<OHOS::AppExecFwk::ExtensionAbilityInfo> extensionInfos;

    int32_t flags = static_cast<int32_t>(
        OHOS::AppExecFwk::GetExtensionAbilityInfoFlag::GET_EXTENSION_ABILITY_INFO_DEFAULT);
    int32_t BASE_USER_RANGE = 200000;
    int32_t userId = IPCSkeleton::GetCallingUid() / BASE_USER_RANGE;

    auto ret = proxy->QueryExtensionAbilityInfosV9(want, flags, userId, extensionInfos);
    if (ret == ERR_OK && !extensionInfos.empty()) {
        TAG_LOGI(AAFwkTag::ASSESSMENT, "assessment QueryExtensionAbilityInfoV9 exists");
        return true;
    }

    TAG_LOGW(AAFwkTag::ASSESSMENT,
        "assessment QueryExtensionAbilityInfoV9 not exists, ret = %{public}d", ret);
    return false;
}

bool AssessmentServiceUtils::GetApplicationLabel(const std::string &bundleName, std::string &label)
{
    auto systemAbilityManager =
        SystemAbilityManagerClient::GetInstance().GetSystemAbilityManager();
    if (!systemAbilityManager) {
        return false;
    }
    sptr<IRemoteObject> remoteObject =
        systemAbilityManager->GetSystemAbility(OHOS::BUNDLE_MGR_SERVICE_SYS_ABILITY_ID);
    if (!remoteObject) {
        return false;
    }

    sptr<OHOS::AppExecFwk::IBundleMgr> proxy = iface_cast<OHOS::AppExecFwk::IBundleMgr>(remoteObject);
    if (proxy == nullptr) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "fetch bundleProxy fail");
        return false;
    }
    auto bundleResourceMgr = proxy->GetBundleResourceProxy();
    if (bundleResourceMgr == nullptr) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "fetch bundleResourceMgr fail");
        return false;
    }

    OHOS::AppExecFwk::BundleResourceInfo bundleResourceInfo;
    uint32_t flags = static_cast<uint32_t>(OHOS::AppExecFwk::ResourceFlag::GET_RESOURCE_INFO_WITH_LABEL);
    auto ret = bundleResourceMgr->GetBundleResourceInfo(bundleName, flags, bundleResourceInfo, 0);
    if (ret != ERR_OK) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "fetch GetApplicationLabel fail, ret: %{public}d", ret);
        return false;
    }
    label = bundleResourceInfo.label;
    return true;
}
}  // namespace AAFwk
}  // namespace OHOS