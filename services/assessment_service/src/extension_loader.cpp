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

#include "extension_loader.h"

#include <dlfcn.h>

#include "hilog_tag_wrapper.h"

namespace OHOS {
namespace AAFwk {

ExtensionLoader::ExtensionLoader(const std::string &soPath) : soPath_(soPath) {}

ExtensionLoader::~ExtensionLoader()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (handle_ != nullptr) {
        dlclose(handle_);
        handle_ = nullptr;
        TAG_LOGI(AAFwkTag::DEFAULT, "dlclose %{private}s", soPath_.c_str());
    }
}

bool ExtensionLoader::InitExtensionLoader()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (handle_ != nullptr) {
        return checkAllFunc_ != nullptr;
    }

    if (!LoadInternal()) {
        TAG_LOGE(AAFwkTag::DEFAULT, "Load %{private}s failed, entering degraded mode", soPath_.c_str());
        return false;
    }

    checkAllFunc_ = reinterpret_cast<CHECK_ALL_FUNC>(dlsym(handle_, "CheckAll"));
    if (checkAllFunc_ == nullptr) {
        TAG_LOGE(AAFwkTag::DEFAULT, "dlsym CheckAll failed: %{private}s", dlerror());
        return false;
    }

    awakeAncoFunc_ = reinterpret_cast<AWAKE_ANCO_FUNC>(dlsym(handle_, "AwakeAnco"));
    if (awakeAncoFunc_ == nullptr) {
        TAG_LOGE(AAFwkTag::DEFAULT, "dlsym AwakeAnco failed: %{private}s", dlerror());
        return false;
    }

    restrictAncoAppFunc = reinterpret_cast<RESTRICT_ANCO_APP_FUNC>(dlsym(handle_, "RestrictAncoApp"));
    if (restrictAncoAppFunc == nullptr) {
        TAG_LOGE(AAFwkTag::DEFAULT, "dlsym RestrictAncoApp failed: %{private}s", dlerror());
        return false;
    }

    activateAllFunc_ = reinterpret_cast<ACTIVATE_ALL_FUNC>(dlsym(handle_, "ActivateAll"));
    if (activateAllFunc_ == nullptr) {
        TAG_LOGW(AAFwkTag::DEFAULT, "dlsym ActivateAll failed: %{private}s, process control will be skipped",
            dlerror());
    }

    deactivateAllFunc_ = reinterpret_cast<DEACTIVATE_ALL_FUNC>(dlsym(handle_, "DeactivateAll"));
    if (deactivateAllFunc_ == nullptr) {
        TAG_LOGW(AAFwkTag::DEFAULT, "dlsym DeactivateAll failed: %{private}s, process control will be skipped",
            dlerror());
    }

    fetchWaiverAppListFunc_ = reinterpret_cast<FETCH_WAIVER_APP_LIST_FUNC>(dlsym(handle_, "FetchWaiverAppList"));
    if (fetchWaiverAppListFunc_ == nullptr) {
        TAG_LOGW(AAFwkTag::DEFAULT, "dlsym FetchWaiverAppList failed: %{private}s, process control will be skipped",
            dlerror());
    }

    TAG_LOGI(AAFwkTag::DEFAULT, "extension loader init success");
    return true;
}

bool ExtensionLoader::LoadInternal()
{
    handle_ = dlopen(soPath_.c_str(), RTLD_NOW);
    if (handle_ == nullptr) {
        TAG_LOGE(AAFwkTag::DEFAULT, "dlopen %{private}s failed: %{private}s",
            soPath_.c_str(), dlerror());
        return false;
    }
    TAG_LOGI(AAFwkTag::DEFAULT, "dlopen %{private}s success", soPath_.c_str());
    return true;
}

bool ExtensionLoader::InvokeCheckAll(const std::vector<std::string> &allowedApps, std::string &failReason)
{
    CHECK_ALL_FUNC checkFunc = nullptr;
    DegradedCallback degradedCb = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        checkFunc = checkAllFunc_;
        degradedCb = degradedCallback_;
    }
    if (checkFunc == nullptr) {
        TAG_LOGW(AAFwkTag::DEFAULT, "CheckAll func is null, degrade");
        if (degradedCb) {
            degradedCb(soPath_, "CheckAll");
        }
        return true; // default pass, failReason left untouched
    }
    return checkFunc(allowedApps, failReason);
}

bool ExtensionLoader::InvokeAwakeAnco()
{
    AWAKE_ANCO_FUNC awakeAncoFunc = nullptr;
    DegradedCallback degradedCb = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        awakeAncoFunc = awakeAncoFunc_;
        degradedCb = degradedCallback_;
    }
    if (awakeAncoFunc == nullptr) {
        TAG_LOGW(AAFwkTag::DEFAULT, "AwakeAnco func is null, degrade");
        if (degradedCb) {
            degradedCb(soPath_, "AwakeAnco");
        }
        return true;
    }
    return awakeAncoFunc();
}

bool ExtensionLoader::InvokeRestrictAncoApp()
{
    RESTRICT_ANCO_APP_FUNC restrictAncoFunc = nullptr;
    DegradedCallback degradedCb = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        restrictAncoFunc = restrictAncoAppFunc;
        degradedCb = degradedCallback_;
    }
    if (restrictAncoFunc == nullptr) {
        TAG_LOGW(AAFwkTag::DEFAULT, "RestrictAncoApp func is null, degrade");
        if (degradedCb) {
            degradedCb(soPath_, "RestrictAncoApp");
        }
        return true;
    }
    return restrictAncoFunc();
}

bool ExtensionLoader::IsDegrade() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return checkAllFunc_ == nullptr;
}

bool ExtensionLoader::InvokeActivateAll(const std::vector<std::string> &allowedApps, std::string &failReason)
{
    ACTIVATE_ALL_FUNC activateFunc = nullptr;
    DegradedCallback degradedCb = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        activateFunc = activateAllFunc_;
        degradedCb = degradedCallback_;
    }
    if (activateFunc == nullptr) {
        TAG_LOGW(AAFwkTag::DEFAULT, "ActivateAll func is null, degrade");
        if (degradedCb) {
            degradedCb(soPath_, "ActivateAll");
        }
        return true; // default pass, failReason left untouched
    }
    bool ret = activateFunc(allowedApps, failReason);
    if (!ret) {
        TAG_LOGE(AAFwkTag::DEFAULT, "ActivateAll failed, reason : %{public}s", failReason.c_str());
    }
    return ret;
}

bool ExtensionLoader::InvokeDeactivateAll(std::string &failReason)
{
    DEACTIVATE_ALL_FUNC deactivateFunc = nullptr;
    DegradedCallback degradedCb = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        deactivateFunc = deactivateAllFunc_;
        degradedCb = degradedCallback_;
    }
    if (deactivateFunc == nullptr) {
        TAG_LOGW(AAFwkTag::DEFAULT, "DeactivateAll func is null, degrade");
        if (degradedCb) {
            degradedCb(soPath_, "DeactivateAll");
        }
        return true; // default pass, failReason left untouched
    }
    bool ret = deactivateFunc(failReason);
    if (!ret) {
        TAG_LOGE(AAFwkTag::DEFAULT, "DeactivateAll failed, reason : %{public}s", failReason.c_str());
    }
    return ret;
}

bool ExtensionLoader::InvokeFetchWaiverAppList(std::vector<std::string> &allowedApps)
{
    FETCH_WAIVER_APP_LIST_FUNC fetchWaiverAppListFunc = nullptr;
    DegradedCallback degradedCb = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fetchWaiverAppListFunc = fetchWaiverAppListFunc_;
        degradedCb = degradedCallback_;
    }
    if (fetchWaiverAppListFunc == nullptr) {
        TAG_LOGW(AAFwkTag::DEFAULT, "FetchWaiverAppList func is null, degrade");
        if (degradedCb) {
            degradedCb(soPath_, "FetchWaiverAppList");
        }
        return true; // default pass
    }
    bool ret = fetchWaiverAppListFunc(allowedApps);
    if (!ret) {
        TAG_LOGE(AAFwkTag::DEFAULT, "FetchWaiverAppList failed");
    }
    return ret;
}

void ExtensionLoader::SetDegradedCallback(DegradedCallback callback)
{
    std::lock_guard<std::mutex> lock(mutex_);
    degradedCallback_ = std::move(callback);
}

} // namespace AAFwk
} // namespace OHOS
