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

#include <sstream>
#include <unordered_map>
#include <sys/time.h>
#include <input_manager.h>
#include <cstring>
#include "assessment_service.h"
#include "callback_manager.h"
#include "hilog_tag_wrapper.h"
#include "if_system_ability_manager.h"
#include "iservice_registry.h"
#include "syspara/parameter.h"
#include "syspara/parameters.h"
#include "system_ability_definition.h"
#include "extension_manager_client.h"
#include "assessment_utils.h"
#include "assessment_api_error_code.h"
#include "assessment_fail_reason.h"
#include "common_event_subscriber.h"
#include "common_event_subscribe_info.h"
#include "common_event_manager.h"
#include "common_event_support.h"
#include "app_mgr_client.h"
#include "app_mgr_interface.h"
#include "singleton.h"
#include "app_mgr_util.h"
#include "ipc_skeleton.h"
#include "ability_manager_client.h"
#include "power_mode_info.h"
#include "power_mgr_client.h"
#include "ability_manager_errors.h"
#include "assessment_ar_model_manager.h"
#include "dcas_rtm_pose_npu_model.h"
#include "nlohmann/json.hpp"
#include "window_manager_lite.h"
using json = nlohmann::json;

namespace OHOS {
namespace AAFwk {
namespace {
const char* const PARAM_ASSESSMENT_IS_ACTIVE = "persist.assessment.is_active";
const char* const PARAM_ANCO_STATE = "anco_state";
const uint64_t MILLISECONDS_UNIT = 1000;
const uint64_t DEFAULT_TIME_SLICE_INTERVAL = 5 * MILLISECONDS_UNIT;
const uint32_t DEFAULT_MAX_DURATION = 8 * 60 * 60 * 1000;
const uint64_t SA_IDLE_MAX_INTERVAL = 25 * 1000;
const int32_t TICKET_LEN = 16;

const char* const ASSESSMENT_COMMON_EVENT_CONFIRMATION = "assessment.event.confirmation";
const char* const ASSESSMENT_COMMON_EVENT_ACK = "assessment.event.ack";
const std::string SCENEBOARD_BUNDLE_NAME = "com.ohos.sceneboard";
const std::string SCENEBOARD_ABILITY_NAME = "com.ohos.sceneboard.systemdialog";
const std::string SYSTEM_UI_BUNDLE_NAME = "com.ohos.commondialog";
const std::string SYSTEM_UI_ABILITY_NAME = "AssessmentServiceDialogAbility";

// Bundles kept usable during an assessment even when the caller does not list
// them. Writing a missed call record is served by the CallLogAbility data share
// extension (authority datashare://com.ohos.calllogability) hosted by
// com.ohos.contactsdataability, which kiosk mode intercepts unless whitelisted.
// The authority is listed too: matching is by bundle name, so it is inert here
// but stays correct on products that ship it as a separate bundle.
const std::vector<std::string> PRESET_KIOSK_BUNDLE_LIST = {
    "com.ohos.calllogability",
    "com.ohos.contacts",
    "com.ohos.mms",
    "com.ohos.contactsdataability",
    "com.ohos.formrenderservice"
};

// Kept in sync with ASSESSMENT_EVENT_CODE_ENV_ANOMALY_DESC in
// interfaces/inner_api/assessment_service/src/assessment_api_error_code.cpp, which
// has internal linkage there and therefore cannot be referenced from here.
const std::string ENV_ANOMALY_FALLBACK_MSG = "Environment Anomaly";

// Translates an environment failure reason into the message reported through the
// callback. AssessmentErrorCode::ENV_ANOMALY is shared by every such failure, so the
// concrete cause is conveyed through the message instead of the code. Reasons that
// are not part of the mapping -- including the ones the closed-source extension
// produces -- fall back to the generic description, which keeps the message stable
// for callers that already rely on it.
std::string AssessmentFailReasonToErrMsg(const std::string &failReason)
{
    static const std::unordered_map<std::string, std::string> REASON_TO_MSG_MAP = {
        { FAIL_REASON_SCREEN_RECORDING, "Screen recording detected" },
        { FAIL_REASON_SCREEN_CASTING, "Screen casting detected" },
        { FAIL_REASON_MULTI_SCREEN, "External screen detected" },
        { FAIL_REASON_IN_CALL, "Phone call in progress" },
        { FAIL_REASON_VIRTUAL_MACHINE, "Virtual machine running detected" },
        { FAIL_REASON_EDM_ADMIN, "Device is managed by an EDM administrator" },
    };
    auto it = REASON_TO_MSG_MAP.find(failReason);
    if (it != REASON_TO_MSG_MAP.end()) {
        return it->second;
    }
    return ENV_ANOMALY_FALLBACK_MSG;
}

enum AssessmentConfirmationOperation : uint32_t {
    CANCEL = 0,
    CONFIRM = 1
};
}

std::mutex AssessmentService::mutex_;
sptr<AssessmentService> AssessmentService::instance_;

AssessmentService::AssessmentService()
{
    TAG_LOGI(AAFwkTag::DEFAULT, "assessment service created");
}

AssessmentService::~AssessmentService()
{
    TAG_LOGI(AAFwkTag::DEFAULT, "assessment service destroy");
}

sptr<AssessmentService> AssessmentService::GetInstance()
{
    std::lock_guard<std::mutex> lock(mutex_);

    if (instance_ == nullptr) {
        instance_ = new AssessmentService();
    }
    return instance_;
}

bool AssessmentService::Init()
{
    examDeathRecipient_ = new ExamDeathRecipient(this);
    eventRunner_ = AppExecFwk::EventRunner::Create("AssessmentSvrMain");
    if (eventRunner_ == nullptr) {
        TAG_LOGE(AAFwkTag::DEFAULT, "null eventRunner_");
        return false;
    }

    eventHandler_ = std::make_shared<AppExecFwk::EventHandler>(eventRunner_);
    if (eventHandler_ == nullptr) {
        TAG_LOGE(AAFwkTag::DEFAULT, "null eventHandler_");
        return false;
    }
    LoadState();
    if (!SubscribeCommonEvent()) {
        TAG_LOGE(AAFwkTag::DEFAULT, "assessment subscribe fail");
        return false;
    }

    if (!InitSubsystems()) {
        TAG_LOGE(AAFwkTag::DEFAULT, "InitSubsystems fail");
        return false;
    }
    // Heavy dependency init (extension-loader dlopen and CallManager IPC) runs on
    // the service thread so that SA OnStart is not blocked on external services.
    // A failure here only degrades the affected checks: some devices ship without
    // the closed-source extension, and telephony may be absent or not ready yet,
    // so neither may prevent the SA from starting. Every consumer of these
    // dependencies fails open on its own (see EnvChecker and ProcessController).
    if (!this->envChecker_.Init()) {
        TAG_LOGE(AAFwkTag::DEFAULT, "EnvChecker init incomplete, some env checks will be skipped");
    }
    this->processController_.SetEnvAnomalyCallback([this]() {
        if (this->eventHandler_ == nullptr) {
            return;
        }
        this->eventHandler_->PostTask([this]() {
            this->OnExternalScreenConnected();
        });
    });
    if (!this->processController_.Init()) {
        TAG_LOGE(AAFwkTag::DEFAULT, "ProcessController init incomplete, call restriction will be skipped");
    }
    
    WatchParameter(
        PARAM_ANCO_STATE,
        AncoStateChangeCallback,
        this);
    UpdateState();

    this->running_ = true;
    this->thread_ = std::thread([this]() {
        this->DoLoop();
    });
    return true;
}

bool AssessmentService::InitSubsystems()
{
    appStateObserver_ = new (std::nothrow) AAFwk::AssessmentServiceAppStateCb(
        [this](const std::string &bundleName, int32_t pid) {
        TAG_LOGE(AAFwkTag::DEFAULT, "AssessmentServiceAppStateCb cb: %{public}s", bundleName.c_str());
        this->AppDieHandle(bundleName, pid);
    });
    if (appStateObserver_ == nullptr) {
        TAG_LOGE(AAFwkTag::DEFAULT, "AssessmentServiceAppStateCb allocation failed");
        return false;
    }
    auto appMgrClient = DelayedSingleton<OHOS::AppExecFwk::AppMgrClient>::GetInstance();
    if (appMgrClient == nullptr) {
        TAG_LOGE(AAFwkTag::DEFAULT, "AppMgrClient get instance failed");
        return false;
    }

    int32_t regResult = appMgrClient->RegisterApplicationStateObserver(appStateObserver_);
    if (regResult != 0) {
        TAG_LOGE(AAFwkTag::DEFAULT, "RegisterApplicationStateObserver failed, result = %{public}d", regResult);
        return false;
    }

    auto inputManager = MMI::InputManager::GetInstance();
    if (inputManager == nullptr) {
        TAG_LOGE(AAFwkTag::DEFAULT, "InputManager get instance failed");
        return false;
    }
    switchId_ = inputManager->SubscribeSwitchEvent(
        std::bind(&AssessmentService::OnSwitchEvent, this, std::placeholders::_1),
        OHOS::MMI::SwitchEvent::SWITCH_LID);
    if (switchId_ < 0) {
        TAG_LOGE(AAFwkTag::DEFAULT, "SubscribeSwitchEvent failed, switchId = %{public}d", switchId_);
    }
    return true;
}

void AssessmentService::LoadState()
{
    bool historyActive = false;
    std::string activeStr = system::GetParameter(PARAM_ASSESSMENT_IS_ACTIVE, "");
    if (!activeStr.empty() && activeStr == "true") {
        historyActive = true;
        TAG_LOGI(AAFwkTag::ASSESSMENT, "Loaded state: isActive=true");
    }
    if (historyActive) {
        TAG_LOGI(AAFwkTag::ASSESSMENT, "need reset state");
        CleanAndResetKioskStatus();
    }
    ClearState();
}

bool AssessmentService::SaveState()
{
    bool updataSuccess = UpdateState();
    if (!updataSuccess) {
        EnterExamParam params = BuildEnterExamParamLockUnsafe();
        AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_SAVE_SYSPARAM_FAIL);
        TAG_LOGW(AAFwkTag::ASSESSMENT, "set parameter fail");
        return false;
    }
    TAG_LOGD(AAFwkTag::ASSESSMENT, "set parameter success");
    TAG_LOGD(AAFwkTag::DEFAULT, "State saved");
    return true;
}

bool AssessmentService::ClearState()
{
    bool updataSuccess = UpdateState();
    if (!updataSuccess) {
        ExitExamParam params = BuildExitExamParamLockUnsafe();
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_ERR_REASON_RESET_SYSPARAM_FAIL, TRACE_ERR_REASON_RESET_SYSPARAM_FAIL);
        TAG_LOGW(AAFwkTag::ASSESSMENT, "reset parameter fail");
        return false;
    }
    TAG_LOGD(AAFwkTag::ASSESSMENT, "reset parameter success");
    TAG_LOGD(AAFwkTag::DEFAULT, "State cleared");
    return true;
}

bool AssessmentService::UpdateState()
{
    std::string ancoState = system::GetParameter(PARAM_ANCO_STATE, "");
    bool isAncoActive = (strcmp(ancoState.c_str(), "0") == 0);
    if (ancoState.empty() || isAncoActive) {
        bool ret = system::SetParameter(PARAM_ASSESSMENT_IS_ACTIVE, isActive_ ? "true" : "false");
        return ret;
    } else {
        isWaittingAncoActive_ = true;
        return envChecker_.AwakeAnco();
    }
}

void AssessmentService::ConfigCurrentSession(const sptr<IRemoteObject> &token, uint32_t duration,
                                             const std::vector<std::string> &allowedApps,
                                             const sptr<IRemoteObject> &callback)
{
    ticket_ = AssessmentServiceUtils::GenerateRandomString(TICKET_LEN);
    callerToken_ = token;
    callback_ = callback;
    CallbackManager::GetInstance().RegisterCallback(token, callback);
    duration = std::min(duration, DEFAULT_MAX_DURATION);
    currentConfig_.duration = (duration == 0) ? DEFAULT_MAX_DURATION : duration;
    currentConfig_.examId = AssessmentServiceUtils::GenerateRandomExamId();
    currentConfig_.examStartTime = AssessmentServiceUtils::GetCurrentAssessmentTimeStamp();
    currentConfig_.allowedApps = allowedApps;
    bundleName_ = allowedApps.back();
    endpointCheckPoint_ = 0;
    isActive_ = false;
    examStatus_ = AssessmentExamStatus::CONFIRMING;
    callingUid_ = IPCSkeleton::GetCallingUid();
    callingPid_ = IPCSkeleton::GetCallingPid();
}

void AssessmentService::CleanupCurrentSession()
{
    std::string restoreFailReason;
    processController_.Deactivate(restoreFailReason);
    if (!restoreFailReason.empty()) {
        // The device could not be fully restored after the assessment ended. The
        // regular exit event has already been published by the caller, because this
        // function resets currentConfig_ and the event reads examId/examStartTime
        // from it, so the failure is reported by a dedicated event built here while
        // the config is still valid. Following the convention for anomalies,
        // exitReason and errorReason carry the same value.
        TAG_LOGE(AAFwkTag::ASSESSMENT,
            "restore after assessment failed, reason: %{public}s", restoreFailReason.c_str());
        ExitExamParam params = BuildExitExamParamLockUnsafe();
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, restoreFailReason.c_str(), restoreFailReason.c_str());
    }
    if (callerToken_ != nullptr) {
        CallbackManager::GetInstance().UnregisterCallback(callerToken_);
    }
    isActive_ = false;
    examStatus_ = AssessmentExamStatus::IDLE;
    callerToken_ = nullptr;
    if (callback_ != nullptr) {
        callback_->RemoveDeathRecipient(examDeathRecipient_);
    }
    callback_ = nullptr;
    currentConfig_ = AssessmentConfig();
    bundleName_ = "";
    endpointCheckPoint_ = 0;
    callingUid_ = 0;
    callingPid_ = 0;
    envCheckResult_ = false;
    powerRunningLocker_ = nullptr;
}

bool AssessmentService::CheckBeginPreconditions(const sptr<IRemoteObject> &token, uint32_t duration,
    const std::vector<std::string> &allowedApps, const sptr<IRemoteObject> &callback, int32_t &errCode)
{
    EnterExamParam params;
    params.bundleName = allowedApps.empty() ? "" : allowedApps.back();
    params.duration = duration;
    params.allowedApps = allowedApps;
    params.examStartTime = static_cast<unsigned long long>(AssessmentServiceUtils::GetCurrentAssessmentTimeStamp());
    if (token == nullptr || callback == nullptr || allowedApps.empty()) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "assessment invalid params");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_INVALID_PARAMS);
        AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_INVALID_PARAMS);
        return false;
    }
    TAG_LOGD(AAFwkTag::ASSESSMENT, "check params success");
    if (is_emulator) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "The capability is not support on the emulator at this time");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_CAPABILITY_NOT_SUPPORT_EMULATOR);
        AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_DEVICE_NOT_SUPPORTED);
        return false;
    }
    if (!AssessmentServiceUtils::CheckDeviceTypeSupported()) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "assessment device not supported");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_CAPABILITY_NOT_SUPPORT);
        AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_DEVICE_NOT_SUPPORTED);
        return false;
    }
    TAG_LOGD(AAFwkTag::ASSESSMENT, "check deviceType success");
    if (!AssessmentServiceUtils::VerifyCallingPermission(PERMISSION_ASSESSMENT_CONFIGURATION)) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "no permission: ohos.permission.ASSESSMENT_CONFIGURATION");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_PERMISSION_DENIED);
        AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_PERMISSION_DENIED);
        return false;
    }
    TAG_LOGD(AAFwkTag::ASSESSMENT, "check permission success");
    return true;
}

bool AssessmentService::CheckEndPreconditionsLocked(const sptr<IRemoteObject> &token, int32_t &errCode)
{
    ExitExamParam params = BuildExitExamParamLockUnsafe();
    if (token == nullptr) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "assessment invalid params");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_INVALID_PARAMS);
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_ERR_REASON_INVALID_PARAMS, TRACE_ERR_REASON_INVALID_PARAMS);
        return false;
    }
    TAG_LOGD(AAFwkTag::ASSESSMENT, "check params success");
    if (is_emulator) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "The capability is not support on the emulator at this time");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_CAPABILITY_NOT_SUPPORT_EMULATOR);
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_ERR_REASON_DEVICE_NOT_SUPPORTED, TRACE_ERR_REASON_DEVICE_NOT_SUPPORTED);
        return false;
    }
    if (!AssessmentServiceUtils::CheckDeviceTypeSupported()) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "assessment device not supported");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_CAPABILITY_NOT_SUPPORT);
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_ERR_REASON_DEVICE_NOT_SUPPORTED, TRACE_ERR_REASON_DEVICE_NOT_SUPPORTED);
        return false;
    }
    TAG_LOGD(AAFwkTag::ASSESSMENT, "check deviceType success");
    if (!AssessmentServiceUtils::VerifyCallingPermission(PERMISSION_ASSESSMENT_CONFIGURATION)) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "no permission: ohos.permission.ASSESSMENT_CONFIGURATION");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_PERMISSION_DENIED);
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_ERR_REASON_PERMISSION_DENIED, TRACE_ERR_REASON_PERMISSION_DENIED);
        return false;
    }
    TAG_LOGD(AAFwkTag::ASSESSMENT, "check permission success");
    return true;
}

ErrCode AssessmentService::Begin(const sptr<IRemoteObject> &token,
                                 uint32_t duration,
                                 const std::vector<std::string> &allowedApps,
                                 const sptr<IRemoteObject> &callback,
                                 int32_t &errCode)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "Begin called, duration: %{public}d, allowedApps size: %{public}zu",
        duration, allowedApps.size());

    if (!CheckBeginPreconditions(token, duration, allowedApps, callback, errCode)) {
        return ERR_OK;
    }

    std::unique_lock<std::mutex> lock(this->mutexSa_);
    RemarkSaIdleLockedUnsafe();
    if (isActive_) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "Assessment already active");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_ASSESSMENT_ALREADY_ACTIVE);
        EnterExamParam params = BuildEnterExamParamLockUnsafe();
        AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_EXAM_ALREADY_STARTED);
        return ERR_OK;
    }
    if (!running_) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "Assessment reject accept request");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_INTERNAL_ERROR);
        return ERR_OK;
    }

    if (examStatus_ == AssessmentExamStatus::CONFIRMING) {
        if (callerToken_ != nullptr) {
            CallbackManager::GetInstance().OnBegin(
                callerToken_, static_cast<int32_t>(AssessmentErrorCode::SYSTEM_ERROR),
                AssessmentErrCodeToErrMsg(AssessmentErrorCode::SYSTEM_ERROR));
            TAG_LOGI(AAFwkTag::ASSESSMENT, "assessment app exam chance be occupied");
        }
    }
    CleanupCurrentSession();
    ConfigCurrentSession(token, duration, allowedApps, callback);
    errCode = ERR_OK;

    bool uiComponentExists = AssessmentServiceUtils::IsSystemDialogAvailable(
        SYSTEM_UI_BUNDLE_NAME, SYSTEM_UI_ABILITY_NAME);
    if (uiComponentExists) {
        auto invokeRet = InvokeSystemDialog();
        TAG_LOGI(AAFwkTag::ASSESSMENT, "Begin phrase invoke system dialog, ret: %{public}d", invokeRet);
        if (invokeRet == ERR_OK) {
            return ERR_OK;
        }
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_INTERNAL_ERROR);
        return ERR_OK;
    }

    ConfirmationBeginLockedUnsafe();
    condSa_.notify_all();

    TAG_LOGI(AAFwkTag::ASSESSMENT, "Begin over, direct to exam state");
    return ERR_OK;
}

ErrCode AssessmentService::End(const sptr<IRemoteObject> &token, int32_t &errCode)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "End called");
    std::unique_lock<std::mutex> lock(this->mutexSa_);
    if (!CheckEndPreconditionsLocked(token, errCode)) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "check fail, so end fail");
        return ERR_OK;
    }
    RemarkSaIdleLockedUnsafe();
    if (!isActive_) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "Assessment not active");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_ASSESSMENT_NOT_ACTIVE);
        ExitExamParam params = BuildExitExamParamLockUnsafe();
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_ERR_REASON_NO_EXAM, TRACE_ERR_REASON_NO_EXAM);
        return ERR_OK;
    }
    int32_t callingUid = IPCSkeleton::GetCallingUid();
    if (callingUid_ != callingUid) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "Assessment be called for other app");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_INVALID_OPERATION);
        ExitExamParam params = BuildExitExamParamLockUnsafe();
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_ERR_REASON_NON_OWNER_END, TRACE_ERR_REASON_NON_OWNER_END);
        return ERR_OK;
    }

    ErrCode ret = ExitKioskModeLockedUnsafe();
    if (ret != ERR_OK) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "assessment exitKioskMode for end fail");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_INTERNAL_ERROR);
        return ERR_OK;
    }

    sptr<IRemoteObject> caller = callerToken_;
    if (caller != nullptr) {
        CallbackManager::GetInstance().OnEnd(caller);
    }
    ExitExamParam params = BuildExitExamParamLockUnsafe();
    AssessmentEventPublisher::PublishExitExamModeEvent(
        params, TRACE_EXIT_REASON_USER_INITIATED_EXIT, TRACE_ERR_REASON_NO_ERROR);
    CleanupCurrentSession();
    ClearState();
    errCode = ERR_OK;
    TAG_LOGI(AAFwkTag::ASSESSMENT, "End over");
    return ERR_OK;
}

ErrCode AssessmentService::IsActive(bool &isActive, int32_t &errCode)
{
    TAG_LOGI(AAFwkTag::ASSESSMENT, "IsActive called");
    errCode = ERR_OK;
    if (is_emulator) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "The capability is not support on the emulator at this time");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_CAPABILITY_NOT_SUPPORT_EMULATOR);
        return ERR_OK;
    }
    if (!AssessmentServiceUtils::CheckDeviceTypeSupported()) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "assessment device not supported");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_CAPABILITY_NOT_SUPPORT);
        return ERR_OK;
    }
    if (!AssessmentServiceUtils::VerifyCallingPermission(PERMISSION_ASSESSMENT_CONFIGURATION)) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "no permission: ohos.permission.ASSESSMENT_CONFIGURATION");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_PERMISSION_DENIED);
        return ERR_OK;
    }

    std::unique_lock<std::mutex> lock(this->mutexSa_);
    RemarkSaIdleLockedUnsafe();
    isActive = isActive_;
    return ERR_OK;
}

ErrCode AssessmentService::GetConfiguration(
    uint32_t &duration, std::vector<std::string> &allowedApps, int32_t &errCode)
{
    TAG_LOGI(AAFwkTag::ASSESSMENT, "GetConfiguration called");
    errCode = ERR_OK;
    if (is_emulator) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "The capability is not support on the emulator at this time");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_CAPABILITY_NOT_SUPPORT_EMULATOR);
        return ERR_OK;
    }
    if (!AssessmentServiceUtils::CheckDeviceTypeSupported()) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "assessment device not supported");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_CAPABILITY_NOT_SUPPORT);
        return ERR_OK;
    }
    if (!AssessmentServiceUtils::VerifyCallingPermission(PERMISSION_ASSESSMENT_CONFIGURATION)) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "no permission: ohos.permission.ASSESSMENT_CONFIGURATION");
        errCode = static_cast<int32_t>(AssessmentApiErrCode::ERR_PERMISSION_DENIED);
        return ERR_OK;
    }

    std::unique_lock<std::mutex> lock(this->mutexSa_);
    RemarkSaIdleLockedUnsafe();
    if (isActive_) {
        duration = currentConfig_.duration;
        allowedApps = currentConfig_.allowedApps;
    }
    return ERR_OK;
}

ErrCode AssessmentService::DownloadARModel()
{
    TAG_LOGI(AAFwkTag::DEFAULT, "AssessmentService DownloadARModel");
    AssessmenModelDownload::GetInstance().CheckModelStatus();
    return ERR_OK;
}

ErrCode AssessmentService::DownloadARModelWithCallback(const sptr<IRemoteObject>& modelStatusCb, int32_t& modelStatus)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "DownloadARModelWithCallback called");
    
    void* callbackToken = (modelStatusCb != nullptr) ? static_cast<void*>(modelStatusCb.GetRefPtr()) : nullptr;
    
    int statusInt = AssessmenModelDownload::GetInstance().CheckModelStatus(callbackToken);
    AssessmentARModelStatus status = static_cast<AssessmentARModelStatus>(statusInt);

    modelStatus = static_cast<int32_t>(status);
    
    if (status == AssessmentARModelStatus::READY) {
        TAG_LOGI(AAFwkTag::DEFAULT, "Model already ready, skip callback");
    }

    return ERR_OK;
}

ErrCode AssessmentService::LoadModel(int32_t& ret)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "LoadModel called");
    ret = DcasRtmPoseNpuModel::GetInstance()->LoadModel();
    if (ret != ERR_OK) {
        TAG_LOGE(AAFwkTag::DEFAULT, "LoadModel failed, ret: %{public}d", ret);
        return ERR_INVALID_VALUE;
    }
    return ret;
}

ErrCode AssessmentService::UnloadModel(int32_t& ret)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "UnloadModel called");
    ret = DcasRtmPoseNpuModel::GetInstance()->UnloadModel();
    if (ret != ERR_OK) {
        TAG_LOGE(AAFwkTag::DEFAULT, "UnloadModel failed, ret: %{public}d", ret);
        return ERR_INVALID_VALUE;
    }
    return ret;
}

ErrCode AssessmentService::Infer(int inputFd, int32_t inputSize, int& outputFd, int32_t& outputSize, int32_t& ret)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "Infer called, inputFd: %{public}d, inputSize: %{public}d", inputFd, inputSize);
    ret = DcasRtmPoseNpuModel::GetInstance()->Infer(inputFd, inputSize, outputFd, outputSize);
    if (ret != ERR_OK) {
        TAG_LOGE(AAFwkTag::DEFAULT, "Infer failed, ret: %{public}d", ret);
        return ERR_INVALID_VALUE;
    }
    return ERR_OK;
}

ErrCode AssessmentService::SetPid(int32_t pid)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "SetPid called");
    AssessmenModelDownload::GetInstance().SetPid(pid);
    return ERR_OK;
}

ErrCode AssessmentService::SetTokenid(uint32_t tokenid)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "SetTokenid called");
    AssessmenModelDownload::GetInstance().SetTokenid(tokenid);
    return ERR_OK;
}

void AssessmentService::NotifyBegin(int32_t code, const std::string &message)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "NotifyBegin called, code: %{public}d", code);
    if (callerToken_ != nullptr) {
        CallbackManager::GetInstance().OnBegin(callerToken_, code, message);
    }
}

void AssessmentService::NotifyInterrupted(int32_t reason, const std::string &message)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "NotifyInterrupted called, reason: %{public}d", reason);
    if (callerToken_ != nullptr) {
        CallbackManager::GetInstance().OnInterrupted(callerToken_, reason, message);
    }
}

void AssessmentService::NotifyEnd()
{
    TAG_LOGI(AAFwkTag::DEFAULT, "NotifyEnd called");
    if (callerToken_ != nullptr) {
        CallbackManager::GetInstance().OnEnd(callerToken_);
    }
}

void AssessmentService::DoLoop()
{
    TAG_LOGI(AAFwkTag::DEFAULT, "Assessment execute enter");
    this->running_ = true;
    while (running_) {
        std::unique_lock<std::mutex> lock(this->mutexSa_);
        if (!running_) {
            break;
        }

        int32_t timeout = this->ComputeNextTaskTimeoutLockedUnsafe();
        TAG_LOGD(AAFwkTag::DEFAULT, "Assessment execute compute next round: %{public}d", timeout);

        auto start = std::chrono::steady_clock::now();
        condSa_.wait_for(lock, std::chrono::milliseconds(timeout));

        this->CheckEndpointAndExecuteTaskLockedUnsafe();

        auto end = std::chrono::steady_clock::now();
        auto delta = static_cast<int32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count());
        delta = std::min(std::max(0, delta), timeout);
        this->CheckAndHandleSaIdleLockedUnsafe(delta);

        TAG_LOGI(AAFwkTag::DEFAULT, "Assessment execute once");
    }
    Destroy();
    TAG_LOGI(AAFwkTag::DEFAULT, "Assessment execute exit");
}

int32_t AssessmentService::ComputeNextTaskTimeoutLockedUnsafe()
{
    if (!isActive_ || callerToken_ == nullptr) {
        return DEFAULT_TIME_SLICE_INTERVAL;
    }

    uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    if (now >= endpointCheckPoint_) {
        return 0;
    }

    uint64_t delta = endpointCheckPoint_ - now;
    if (delta > DEFAULT_TIME_SLICE_INTERVAL) {
        return static_cast<int32_t>(DEFAULT_TIME_SLICE_INTERVAL);
    }
    return static_cast<int32_t>(delta);
}

void AssessmentService::CheckEndpointAndExecuteTaskLockedUnsafe()
{
    if (!isActive_) {
        return;
    }
    if (callerToken_ == nullptr) {
        return;
    }
    uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    if (now >= endpointCheckPoint_) {
        this->TimeoutLockedUnsafe();
    }
}

void AssessmentService::CheckAndHandleSaIdleLockedUnsafe(int32_t delta)
{
    if (!isActive_ && examStatus_ == AssessmentExamStatus::IDLE) {
        accumulateIdleTime_ += static_cast<uint64_t>(delta);
        if (accumulateIdleTime_ > SA_IDLE_MAX_INTERVAL) {
            this->running_ = false;
        }
    } else {
        accumulateIdleTime_ = 0;
    }
}

void AssessmentService::RemarkSaIdleLockedUnsafe()
{
    accumulateIdleTime_ = 0;
}

void AssessmentService::Quit()
{
    if (this->running_) {
        this->running_ = false;
        condSa_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
    }
}

void AssessmentService::Destroy()
{
    auto sam = SystemAbilityManagerClient::GetInstance().GetSystemAbilityManager();
    if (sam != nullptr) {
        sam->UnloadSystemAbility(ASSESSMENT_SERVICE_ID);
    }
}

bool AssessmentService::SubscribeCommonEvent()
{
    OHOS::EventFwk::MatchingSkills matchingSkills;
    matchingSkills.AddEvent(ASSESSMENT_COMMON_EVENT_CONFIRMATION);
    matchingSkills.AddEvent(OHOS::EventFwk::CommonEventSupport::COMMON_EVENT_ENTER_HIBERNATE);
    matchingSkills.AddEvent(OHOS::EventFwk::CommonEventSupport::COMMON_EVENT_EXIT_HIBERNATE);
    matchingSkills.AddEvent(OHOS::EventFwk::CommonEventSupport::COMMON_EVENT_SHUTDOWN);
    matchingSkills.AddEvent(OHOS::EventFwk::CommonEventSupport::COMMON_EVENT_POWER_SAVE_MODE_CHANGED);
    matchingSkills.AddEvent(OHOS::EventFwk::CommonEventSupport::COMMON_EVENT_BOOT_COMPLETED);
    OHOS::EventFwk::CommonEventSubscribeInfo subscribeInfo(matchingSkills);

    this->assessmentEventObserver_ = AssessmentEventObserver::Create(subscribeInfo,
        std::bind(&AssessmentService::DispatchEvent, this, std::placeholders::_1));
    if (this->assessmentEventObserver_ == nullptr) {
        TAG_LOGE(AAFwkTag::DEFAULT, "assessment subscribe null systemEventObserver_");
        return false;
    }
    if (!this->assessmentEventObserver_->Subscribe()) {
        TAG_LOGE(AAFwkTag::DEFAULT, "assessment subscribe fail");
        return false;
    }

    TAG_LOGI(AAFwkTag::DEFAULT, "assessment subscribe success");
    return true;
}

void AssessmentService::UnsubscribeCommonEvent()
{
    if (this->assessmentEventObserver_ == nullptr) {
        return;
    }
    this->assessmentEventObserver_->Unsubscribe();
}

void AssessmentService::PostCommonEventForSystemDialog(const std::string &ticket)
{
    OHOS::EventFwk::CommonEventPublishInfo publishInfo;
    OHOS::AAFwk::Want want;
    want.SetAction(ASSESSMENT_COMMON_EVENT_ACK);
    want.SetParam("ticket", ticket);
    OHOS::EventFwk::CommonEventData event(want);
    OHOS::EventFwk::CommonEventManager::PublishCommonEvent(event, publishInfo, nullptr);
}

int32_t AssessmentService::InvokeSystemDialog()
{
    std::string label;
    if (!AssessmentServiceUtils::GetApplicationLabel(bundleName_, label)) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "GetApplicationLabel fail");
    }

    OHOS::AAFwk::Want want;
    want.SetElementName(SCENEBOARD_BUNDLE_NAME, SCENEBOARD_ABILITY_NAME);
    json root;
    root["ability.want.params.uiExtensionType"] = "sysDialog/common";
    root["ticket"] = ticket_;
    root["bundleName"] = bundleName_;
    root["appName"] = label;
    std::string parameters = root.dump();

    std::string ticket = ticket_;
    sptr<AssessmentAbilityConnection> connection = sptr<AssessmentAbilityConnection>(
        new (std::nothrow)AssessmentAbilityConnection(
            SYSTEM_UI_BUNDLE_NAME, SYSTEM_UI_ABILITY_NAME, parameters,
            [ticket, this]() {
                this->BeginDialogSystemError(ticket);
            }));
    if (connection == nullptr) {
        TAG_LOGW(AAFwkTag::DEFAULT, "connection is nullptr.");
        return static_cast<int32_t>(AssessmentApiErrCode::ERR_INTERNAL_ERROR);
    }
    constexpr int32_t DEFAULT_VALUE = -1;
    auto ret = OHOS::AAFwk::ExtensionManagerClient::GetInstance().ConnectServiceExtensionAbility(
        want, connection, nullptr, DEFAULT_VALUE);
    TAG_LOGI(AAFwkTag::DEFAULT, "assessment ConnectServiceExtensionAbility ret is:%{public}d.", ret);
    if (ret != ERR_OK) {
        return static_cast<int32_t>(AssessmentApiErrCode::ERR_INTERNAL_ERROR);
    }
    return ERR_OK;
}

void AssessmentService::HandleBegin(const std::string &ticket, uint32_t operation)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "assessment handle begin %{public}s, %{public}d", ticket.c_str(), operation);
    if (operation != AssessmentConfirmationOperation::CANCEL
        && operation != AssessmentConfirmationOperation::CONFIRM) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "assessment invalid operation: %{public}d, ignore", operation);
        return;
    }
    std::unique_lock<std::mutex> lock(this->mutexSa_);
    if (this->examStatus_ != AssessmentExamStatus::CONFIRMING) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "assessment is not confirmation state, ignore");
        return;
    }
    if (ticket_ != ticket) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "assessment replay ticket: %{public}s, ignore", ticket.c_str());
        return;
    }

    PostCommonEventForSystemDialog(ticket);
    if (operation == AssessmentConfirmationOperation::CANCEL) {
        EnterExamParam params = BuildEnterExamParamLockUnsafe();
        AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_USER_CANCEL);
        TAG_LOGW(AAFwkTag::ASSESSMENT, "user cancel enter exam dialog");
        CancelBeginLockedUnsafe();
    } else if (operation == AssessmentConfirmationOperation::CONFIRM) {
        TAG_LOGI(AAFwkTag::ASSESSMENT, "user confirm enter exam dialog");
        ConfirmationBeginLockedUnsafe();
        condSa_.notify_all();
    }
}

void AssessmentService::EnvCheckFailedLockedUnsafe(const std::string &failReason)
{
    TAG_LOGE(AAFwkTag::ASSESSMENT,
        "Environment check failed after user confirmation, reason: %{public}s", failReason.c_str());
    // Every environment failure keeps reporting ENV_ANOMALY as the code; the concrete
    // cause is conveyed through the message instead.
    CallbackManager::GetInstance().OnBegin(callerToken_,
        static_cast<int32_t>(AssessmentErrorCode::ENV_ANOMALY),
        AssessmentFailReasonToErrMsg(failReason));
    EnterExamParam params = BuildEnterExamParamLockUnsafe();
    AssessmentEventPublisher::PublishEnterExamModeEvent(params, failReason.c_str());
    CleanupCurrentSession();
}

void AssessmentService::ConfirmationBeginLockedUnsafe()
{
    auto cleanUp = [this]() {
        CallbackManager::GetInstance().OnBegin(callerToken_,
            static_cast<int32_t>(AssessmentErrorCode::SYSTEM_ERROR),
            AssessmentErrCodeToErrMsg(AssessmentErrorCode::SYSTEM_ERROR));
        CleanupCurrentSession();
    };

    std::string failReason;
    envCheckResult_ = envChecker_.CheckAll(failReason);
    if (!envCheckResult_) {
        EnvCheckFailedLockedUnsafe(failReason);
        return;
    }
    TAG_LOGI(AAFwkTag::ASSESSMENT, "Environment check success");

    std::string ctrlFailReason;
    bool activated = processController_.Activate(currentConfig_.allowedApps, ctrlFailReason);
    if (!activated) {
        TAG_LOGE(AAFwkTag::ASSESSMENT, "process control failed, reason: %{public}s, interrupt assessment",
            ctrlFailReason.c_str());
        EnterExamParam params = BuildEnterExamParamLockUnsafe();
        AssessmentEventPublisher::PublishEnterExamModeEvent(params, ctrlFailReason.c_str());
        cleanUp();
        return;
    }

    CloseForegroundFloatingWindow();

    if (EnterKioskModeLockedUnsafe() != ERR_OK) {
        cleanUp();
        return;
    }

    auto pt = std::chrono::system_clock::now() + std::chrono::milliseconds(currentConfig_.duration);
    endpointCheckPoint_ = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(pt.time_since_epoch()).count());
    isActive_ = true;
    examStatus_ = AssessmentExamStatus::ACTIVE;
    bool saveStateRet = SaveState();
    callback_->AddDeathRecipient(examDeathRecipient_);
    CallbackManager::GetInstance().OnBegin(callerToken_,
        static_cast<int32_t>(AssessmentErrorCode::OK),
        AssessmentErrCodeToErrMsg(AssessmentErrorCode::OK));
    if (!saveStateRet) {
        return;
    }
    EnterExamParam params = BuildEnterExamParamLockUnsafe();
    AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_NO_ERROR);
    TAG_LOGI(AAFwkTag::ASSESSMENT, "Exam start, duration: %{public}d", currentConfig_.duration);
}

void AssessmentService::CancelBeginLockedUnsafe()
{
    if (callerToken_ != nullptr) {
        CallbackManager::GetInstance().OnBegin(
            callerToken_, static_cast<int32_t>(AssessmentErrorCode::USER_CANCEL),
            AssessmentErrCodeToErrMsg(AssessmentErrorCode::USER_CANCEL));
    }
    CleanupCurrentSession();
    ClearState();
}

void AssessmentService::TimeoutLockedUnsafe()
{
    ErrCode ret = ExitKioskModeLockedUnsafe();
    if (ret != ERR_OK) {
        TAG_LOGI(AAFwkTag::ASSESSMENT, "assessment exitKioskMode for timeout fail");
        return;
    }
    TAG_LOGI(AAFwkTag::ASSESSMENT, "assessment exitKioskMode for timeout successfully");
    if (callerToken_ != nullptr) {
        CallbackManager::GetInstance().OnInterrupted(
            callerToken_, static_cast<int32_t>(AssessmentErrorCode::TIMEOUT),
            AssessmentErrCodeToErrMsg(AssessmentErrorCode::TIMEOUT));
    }
    ExitExamParam params = BuildExitExamParamLockUnsafe();
    AssessmentEventPublisher::PublishExitExamModeEvent(
        params, TRACE_EXIT_REASON_TIMEOUT, TRACE_ERR_REASON_NO_ERROR);
    CleanupCurrentSession();
    ClearState();
}

ErrCode AssessmentService::EnterKioskModeLockedUnsafe()
{

    std::string ancoState = system::GetParameter(PARAM_ANCO_STATE, "");
    if (!ancoState.empty()) {
        bool ret = envChecker_.RestrictAncoApp();
        if (!ret) {
            TAG_LOGW(AAFwkTag::ASSESSMENT, "assessment RestrictAncoApp failed");
            EnterExamParam params = BuildEnterExamParamLockUnsafe();
            AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_KILL_ANCO_APP_FAILED);
            return static_cast<int32_t>(AssessmentErrorCode::SYSTEM_ERROR);
        }
    }
    TAG_LOGI(AAFwkTag::ASSESSMENT, "assessment RestrictAncoApp successfully");
    
    bool retRestrictScreenOff = RestrictScreenOff(true);
    if (!retRestrictScreenOff) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "Enter assessment retRestrictScreenOff failed");
        EnterExamParam params = BuildEnterExamParamLockUnsafe();
        AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_LOCK_SCREENOFF_FAILED);
        return static_cast<int32_t>(AssessmentErrorCode::SYSTEM_ERROR);
    }
    TAG_LOGD(AAFwkTag::ASSESSMENT, "Enter assessment retRestrictScreenOff successfully");

    EnterExamParam params = BuildEnterExamParamLockUnsafe();
    std::vector<std::string> whiteAppList = GetKioskAppList();
    std::shared_ptr<OHOS::AAFwk::AbilityManagerClient> abilityManagerClient
        = OHOS::AAFwk::AbilityManagerClient::GetInstance();
    ErrCode retSetAppList = abilityManagerClient->AddKioskApplicationList(whiteAppList);
    if (retSetAppList != ERR_OK) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "assessment set application list fail, %{public}d", retSetAppList);
        AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_CALL_KIOSK_FAIL);
        return retSetAppList;
    }
    TAG_LOGI(AAFwkTag::ASSESSMENT, "assessment set application list successfully");
    ErrCode retEnterKioskMode = abilityManagerClient->EnterKioskMode(callerToken_, 1);
    if (retEnterKioskMode != ERR_OK) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "assessment EnterKioskMode fail, %{public}d", retEnterKioskMode);
        AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_CALL_KIOSK_FAIL);
        return retEnterKioskMode;
    }
    TAG_LOGI(AAFwkTag::ASSESSMENT, "assessment EnterKioskMode successfully");
    return ERR_OK;
}

ErrCode AssessmentService::ExitKioskModeLockedUnsafe()
{
    bool retRestrictScreenOff = RestrictScreenOff(false);
    if (!retRestrictScreenOff) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "Exit assessment RestrictScreenOff fail");
        ExitExamParam params = BuildExitExamParamLockUnsafe();
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_ERR_REASON_LOCK_SCREENOFF_FAILED, TRACE_ERR_REASON_LOCK_SCREENOFF_FAILED);
        return static_cast<int32_t>(AssessmentErrorCode::SYSTEM_ERROR);
    }
    TAG_LOGD(AAFwkTag::ASSESSMENT, "Exit assessment RestrictScreenOff successfully");
    std::shared_ptr<OHOS::AAFwk::AbilityManagerClient> abilityManagerClient
        = OHOS::AAFwk::AbilityManagerClient::GetInstance();
    const int tries = 3;
    const int32_t TIMEOUT = 200;
    ErrCode lastCode = ERR_OK;
    for (int i = 0; i < tries; i++) {
        lastCode = abilityManagerClient->ExitKioskMode(callerToken_);
        if (lastCode == ERR_OK) {
            break;
        }
        TAG_LOGW(AAFwkTag::ASSESSMENT,
            "assessment exitKioskMode %{public}d time, ret %{public}d", i + 1, lastCode);
        if (lastCode == OHOS::AAFwk::NativeFreeInstallError::INVALID_PARAMETERS_ERR
            || lastCode == OHOS::AAFwk::ERR_KIOSK_MODE_NOT_IN_WHITELIST) {
            lastCode = ERR_OK;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(TIMEOUT));
    }
    if (lastCode != ERR_OK) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "assessment exitKioskMode failed, %{public}d", lastCode);
        ExitExamParam params = BuildExitExamParamLockUnsafe();
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_ERR_REASON_CALL_KIOSK_FAIL, TRACE_ERR_REASON_CALL_KIOSK_FAIL);
        return lastCode;
    }

    TAG_LOGI(AAFwkTag::ASSESSMENT, "assessment exitKioskMode successfully");
    std::vector<std::string> whiteAppList = GetKioskAppList();
    ErrCode retDelAppList = abilityManagerClient->DeleteKioskApplicationList(whiteAppList);
    if (retDelAppList != ERR_OK) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "assement deleteKioskApplicationList failed, %{public}d", retDelAppList);
    }
    return ERR_OK;
}

void AssessmentService::AppDieHandle(const std::string &bundleName, int32_t pid)
{
    std::unique_lock<std::mutex> lock(this->mutexSa_);
    if (!isActive_) {
        return;
    }
    if (bundleName_ != bundleName || callingPid_ != pid) {
        return;
    }
    AppDieLockedUnsafe();
    TAG_LOGI(AAFwkTag::ASSESSMENT, "assement clear app: %{public}s for app died, pid: %{public}d",
        bundleName.c_str(), pid);
}

void AssessmentService::AppDieLockedUnsafe()
{
    ErrCode ret = ExitKioskModeLockedUnsafe();
    if (ret != ERR_OK) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "assement exit kiosk failed, %{public}d", ret);
    }
    ExitExamParam params = BuildExitExamParamLockUnsafe();
    AssessmentEventPublisher::PublishExitExamModeEvent(
        params, TRACE_ERR_REASON_APP_DIED, TRACE_ERR_REASON_APP_DIED);
    CleanupCurrentSession();
    ClearState();
}

void AssessmentService::EnvAnomalyLockedUnsafe()
{
    if (!isActive_ || callerToken_ == nullptr) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "Assessment not active");
        return;
    }

    ErrCode ret = ExitKioskModeLockedUnsafe();
    if (ret != ERR_OK) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "assessment exitKioskMode for end fail");
        return;
    }
    CallbackManager::GetInstance().OnInterrupted(
        callerToken_, static_cast<int32_t>(AssessmentErrorCode::ENV_ANOMALY),
        AssessmentErrCodeToErrMsg(AssessmentErrorCode::ENV_ANOMALY));
    CleanupCurrentSession();
    ClearState();
}

void AssessmentService::DispatchEvent(const OHOS::EventFwk::CommonEventData& eventData)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "assessment dispatch_event");
    const OHOS::AAFwk::Want& want = eventData.GetWant();
    std::string action = want.GetAction();
    if (action == ASSESSMENT_COMMON_EVENT_CONFIRMATION) {
        std::string ticket = want.GetStringParam("ticket");
        int operation = want.GetIntParam("operation", 2);
        HandleBegin(ticket, operation);
        TAG_LOGI(AAFwkTag::DEFAULT, "assessment receive ticket:%{public}s, operation:%{public}d for handle begin",
            ticket.c_str(), operation);
    } else if (action == OHOS::EventFwk::CommonEventSupport::COMMON_EVENT_ENTER_HIBERNATE) {
        std::unique_lock<std::mutex> lock(this->mutexSa_);
        ExitExamParam params = BuildExitExamParamLockUnsafe();
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_EXIT_REASON_ENTER_HIBERNATE, TRACE_ERR_REASON_NO_ERROR);
        TAG_LOGI(AAFwkTag::DEFAULT, "System entered HIBERNATE");
    } else if (action == OHOS::EventFwk::CommonEventSupport::COMMON_EVENT_EXIT_HIBERNATE) {
        std::unique_lock<std::mutex> lock(this->mutexSa_);
        EnterExamParam params = BuildEnterExamParamLockUnsafe();
        AssessmentEventPublisher::PublishEnterExamModeEvent(params, TRACE_ERR_REASON_NO_ERROR);
        TAG_LOGI(AAFwkTag::DEFAULT, "System exited HIBERNATE");
    } else if (action == OHOS::EventFwk::CommonEventSupport::COMMON_EVENT_SHUTDOWN) {
        std::unique_lock<std::mutex> lock(this->mutexSa_);
        ExitExamParam params = BuildExitExamParamLockUnsafe();
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_EXIT_REASON_SHUTDOWN, TRACE_ERR_REASON_NO_ERROR);
        TAG_LOGI(AAFwkTag::DEFAULT, "System shutdown");
    } else if (action == OHOS::EventFwk::CommonEventSupport::COMMON_EVENT_POWER_SAVE_MODE_CHANGED) {
        int32_t code = eventData.GetCode();
        TAG_LOGI(AAFwkTag::ASSESSMENT,
            "assessment POWER_SAVE_MODE_CHANGED, mode: %{public}u", code);
        if (code == static_cast<int32_t>(OHOS::PowerMgr::PowerMode::EXTREME_POWER_SAVE_MODE)) {
            std::unique_lock<std::mutex> lock(this->mutexSa_);
            ExitExamParam params = BuildExitExamParamLockUnsafe();
            AssessmentEventPublisher::PublishExitExamModeEvent(
                params, TRACE_EXIT_REASON_ENTER_POWER_SAVE_MODE, TRACE_ERR_REASON_NO_ERROR);
            this->EnvAnomalyLockedUnsafe();
        }
    } else if (action == OHOS::EventFwk::CommonEventSupport::COMMON_EVENT_BOOT_COMPLETED) {
        std::unique_lock<std::mutex> lock(this->mutexSa_);
        ExitExamParam params = BuildExitExamParamLockUnsafe();
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_EXIT_REASON_DEVICE_REBOOT, TRACE_ERR_REASON_NO_ERROR);
        TAG_LOGI(AAFwkTag::DEFAULT, "System BOOT_COMPLETED");
    }
}

void AssessmentService::AncoStateChangeCallback(const char *key, const char *value, void *context)
{
    TAG_LOGI(AAFwkTag::DEFAULT, "AncoStateChangeCallback called, key: %{public}s, value: %{public}s", key, value);
    AssessmentService* service = reinterpret_cast<AssessmentService*>(context);
    if (service == nullptr) {
        TAG_LOGE(AAFwkTag::DEFAULT, "AncoStateChangeCallback called, invalid service");
        return;
    }
    std::unique_lock<std::mutex> lock(service->mutexSa_);
    TAG_LOGI(AAFwkTag::DEFAULT,
             "AncoStateChangeCallback called, isWaittingAncoActive_: %{public}s",
             service->isWaittingAncoActive_ ? "true" : "false");
    bool isAncoStateKey = (strcmp(key, PARAM_ANCO_STATE) == 0);
    bool isAncoActive = (strcmp(value, "0") == 0);
    if (service->isWaittingAncoActive_ && isAncoStateKey && isAncoActive) {
        system::SetParameter(PARAM_ASSESSMENT_IS_ACTIVE, service->isActive_ ? "true" : "false");
        service->isWaittingAncoActive_ = false;
    }
}

void AssessmentService::OnSwitchEvent(std::shared_ptr<OHOS::MMI::SwitchEvent> event)
{
    if (event == nullptr) {
        TAG_LOGE(AAFwkTag::DEFAULT, "SwitchEvent is null");
        return;
    }
    if (event -> GetSwitchType() != OHOS::MMI::SwitchEvent::SWITCH_LID) {
        TAG_LOGE(AAFwkTag::DEFAULT, "Not LID Event");
        return;
    }
    int32_t switchValue = event->GetSwitchValue();
    if (switchValue == OHOS::MMI::SwitchEvent::SWITCH_ON) {
        TAG_LOGE(AAFwkTag::DEFAULT, "Lid_Open");
    } else {
        TAG_LOGE(AAFwkTag::DEFAULT, "Lid_Close");
        std::unique_lock<std::mutex> lock(this->mutexSa_);
        ExitExamParam params = BuildExitExamParamLockUnsafe();
        AssessmentEventPublisher::PublishExitExamModeEvent(
            params, TRACE_EXIT_REASON_LID_CLOSED, TRACE_ERR_REASON_NO_ERROR);
        this->EnvAnomalyLockedUnsafe();
    }
}

void AssessmentService::OnExternalScreenConnected()
{
    std::unique_lock<std::mutex> lock(this->mutexSa_);
    // A callback can still be in flight on the RenderService thread while the
    // assessment is being torn down. Bail out first, so that neither the blocking
    // multi-screen check nor a spurious exit event happens for a finished session.
    if (!isActive_) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "assessment not active, ignore external screen event");
        return;
    }
    // Re-run the very same judgement used before the assessment started, so the
    // "screen count <= 1" exemption for devices without a built-in screen
    // applies to hotplug as well.
    if (!this->processController_.IsMultiScreen()) {
        TAG_LOGI(AAFwkTag::ASSESSMENT, "screen connected but still not multi-screen, keep assessment");
        return;
    }
    TAG_LOGE(AAFwkTag::ASSESSMENT, "external screen connected during assessment, interrupt");
    // Published before the interruption, because EnvAnomalyLockedUnsafe() ends up in
    // CleanupCurrentSession() which resets currentConfig_, and the event reads
    // examId/examStartTime from it. This is an anomaly rather than a check failure,
    // so errorReason stays NO_ERROR.
    ExitExamParam params = BuildExitExamParamLockUnsafe();
    AssessmentEventPublisher::PublishExitExamModeEvent(
        params, EXIT_REASON_EXTERNAL_MONITOR, TRACE_ERR_REASON_NO_ERROR);
    this->EnvAnomalyLockedUnsafe();
}

bool AssessmentService::GetEnvCheckResult()
{
    // Returns the cached result of the check the current session was admitted with.
    // It deliberately does not re-run CheckAll(): that would repeat a series of
    // blocking IPC calls and, because mutexSa_ is not recursive, would self-deadlock
    // whenever the caller already holds that lock.
    TAG_LOGI(AAFwkTag::ASSESSMENT, "GetEnvCheckResult called");
    return envCheckResult_;
}

void AssessmentService::BeginDialogSystemError(const std::string &ticket)
{
    std::unique_lock<std::mutex> lock(this->mutexSa_);
    if (this->ticket_ != ticket) {
        return;
    }
    if (isActive_) {
        return;
    }
    if (callerToken_ != nullptr) {
        CallbackManager::GetInstance().OnBegin(
            callerToken_, static_cast<int32_t>(AssessmentErrorCode::SYSTEM_ERROR),
            AssessmentErrCodeToErrMsg(AssessmentErrorCode::SYSTEM_ERROR));
    }
    CleanupCurrentSession();
    ClearState();
    TAG_LOGI(AAFwkTag::ASSESSMENT, "BeginDialogSystemError called");
}

bool AssessmentService::RestrictScreenOff(bool enable)
{
    auto &powerClient = PowerMgr::PowerMgrClient::GetInstance();
    ErrCode powerRunningCode = ERR_OK;
    if (enable) {
        powerRunningLocker_ = powerClient.CreateRunningLock(
            "AssessmentRequest", PowerMgr::RunningLockType::RUNNINGLOCK_SCREEN);
        powerRunningCode = powerRunningLocker_->Lock();
    } else if (powerRunningLocker_ != nullptr) {
        powerRunningCode = powerRunningLocker_->UnLock();
        powerRunningLocker_ = nullptr;
    }
    if (powerRunningCode != ERR_OK) {
        return false;
    }

    PowerMgr::PowerErrors powerError = powerClient.SetInterfaceCallFilteringStrategy(enable ?
        PowerMgr::InterfaceCallFilteringStrategy::SUSPEND_DEVICE_FILTERING :
        PowerMgr::InterfaceCallFilteringStrategy::SUSPEND_DEVICE_NOT_FILTERING);
    if (powerError != PowerMgr::PowerErrors::ERR_OK) {
        return false;
    }
    powerError = powerClient.SetLidFilteringStrategy(enable ?
        PowerMgr::LidFilteringStrategy::LID_CLOSE_FILTERING :
        PowerMgr::LidFilteringStrategy::LID_CLOSE_NOT_FILTERING);
    if (powerError != PowerMgr::PowerErrors::ERR_OK) {
        return false;
    }
    powerError = powerClient.SetPowerKeyFilteringStrategy(enable ?
        PowerMgr::PowerKeyFilteringStrategy::POWER_KEY_UP_SHORT_PRESS_FILTERING :
        PowerMgr::PowerKeyFilteringStrategy::POWER_KEY_UP_SHORT_PRESS_NOT_FILTERING);
    if (powerError != PowerMgr::PowerErrors::ERR_OK) {
        return false;
    }
    return true;
}

std::vector<std::string> AssessmentService::GetKioskAppList()
{
    std::vector<std::string> result = currentConfig_.allowedApps;
    result.insert(result.end(), PRESET_KIOSK_BUNDLE_LIST.begin(), PRESET_KIOSK_BUNDLE_LIST.end());
    const std::string PARAM_IME_KEY = "persist.sys.default_ime";
    std::string inputName = system::GetParameter(PARAM_IME_KEY, "");
    if (!inputName.empty()) {
        size_t pos = inputName.find("/");
        if (pos != std::string::npos) {
            inputName = inputName.substr(0, pos);
        }
        result.push_back(inputName);
        TAG_LOGE(AAFwkTag::ASSESSMENT, "assessment fetch ime default: %{public}s", inputName.c_str());
    }

    std::vector<std::string> extAppList;
    envChecker_.FetchWaiverAppList(extAppList);
    result.insert(result.end(), extAppList.begin(), extAppList.end());

    TAG_LOGI(AAFwkTag::ASSESSMENT, "assessment kiosk whitelist size: %{public}zu", result.size());
    return result;
}

EnterExamParam AssessmentService::BuildEnterExamParamLockUnsafe()
{
    EnterExamParam params;
    params.bundleName = bundleName_;
    params.examId = static_cast<unsigned long long>(currentConfig_.examId);
    params.examStartTime = static_cast<unsigned long long>(currentConfig_.examStartTime);
    params.duration = static_cast<unsigned long long>(currentConfig_.duration);
    params.allowedApps = currentConfig_.allowedApps;
    // Read the cached result of the check this session was admitted with, rather
    // than re-running CheckAll() here: this function is called while mutexSa_ is
    // held, and the checks are blocking IPC calls.
    params.envCheckResult = envCheckResult_;
    return params;
}

ExitExamParam AssessmentService::BuildExitExamParamLockUnsafe()
{
    ExitExamParam params;
    params.bundleName = bundleName_;
    params.examId = static_cast<unsigned long long>(currentConfig_.examId);
    params.examStartTime = static_cast<unsigned long long>(currentConfig_.examStartTime);
    return params;
}

void AssessmentService::OnRemoteDied(const wptr<OHOS::IRemoteObject> &remoteObject)
{
    sptr<IRemoteObject> remote = remoteObject.promote();
    if (remote != nullptr) {
        std::unique_lock<std::mutex> lock(this->mutexSa_);
        if (remote == callback_) {
            AppDieLockedUnsafe();
        }
        TAG_LOGI(AAFwkTag::ASSESSMENT, "assessment remote object died");
    }
}

void AssessmentService::ExamDeathRecipient::OnRemoteDied(const wptr<IRemoteObject> &remoteObject)
{
    sptr<AssessmentService> s = service_.promote();
    if (s) {
        s->OnRemoteDied(remoteObject);
    }
}

void AssessmentService::CleanAndResetKioskStatus()
{
    const int32_t EXAM_TYPE = 1;
    std::shared_ptr<OHOS::AAFwk::AbilityManagerClient> abilityManagerClient
        = OHOS::AAFwk::AbilityManagerClient::GetInstance();
    if (abilityManagerClient == nullptr) {
        return;
    }
    AAFwk::KioskStatus kioskStatus;
    ErrCode statusRet = abilityManagerClient->GetKioskStatus(kioskStatus);
    if (statusRet != ERR_OK) {
        TAG_LOGW(AAFwkTag::ASSESSMENT, "GetKioskStatus fail, ret: %{public}d", statusRet);
        return;
    }
    if (!kioskStatus.isKioskMode_ || kioskStatus.kioskType_ != EXAM_TYPE
        || kioskStatus.kioskToken_ == nullptr) {
        TAG_LOGI(AAFwkTag::ASSESSMENT, "ignore clean assessment task");
        return;
    }

    const int tries = 3;
    const int32_t TIMEOUT = 200;
    ErrCode lastCode = ERR_OK;
    for (int i = 0; i < tries; i++) {
        lastCode = abilityManagerClient->ExitKioskMode(kioskStatus.kioskToken_);
        if (lastCode == ERR_OK) {
            break;
        }
        TAG_LOGW(AAFwkTag::ASSESSMENT,
            "exitKioskMode %{public}d time, ret %{public}d", i + 1, lastCode);
        if (lastCode == OHOS::AAFwk::NativeFreeInstallError::INVALID_PARAMETERS_ERR
            || lastCode == OHOS::AAFwk::ERR_KIOSK_MODE_NOT_IN_WHITELIST) {
            lastCode = ERR_OK;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(TIMEOUT));
    }
    if (lastCode != ERR_OK) {
        TAG_LOGW(AAFwkTag::ASSESSMENT,
            "exitKioskMode failed for clean assessment  task, %{public}d", lastCode);
        return;
    }
    TAG_LOGI(AAFwkTag::ASSESSMENT, "exitKioskMode successfully for clean assessment task");
}

void AssessmentService::CloseForegroundFloatingWindow()
{
    OHOS::Rosen::WindowInfoOption opt;
    opt.windowInfoFilterOption = OHOS::Rosen::WindowInfoFilterOption::FOREGROUND;
    opt.windowInfoTypeOption   = OHOS::Rosen::WindowInfoTypeOption::WINDOW_META_INFO;
    std::vector<sptr<OHOS::Rosen::WindowInfo>> infos;
    auto& windowManagerLite = OHOS::Rosen::WindowManagerLite::GetInstance();
    auto windowRet = windowManagerLite.ListWindowInfo(opt, infos);
    if (windowRet != OHOS::Rosen::WMError::WM_OK) {
        TAG_LOGE(AAFwkTag::ASSESSMENT,
            "assessment listwindow ret: %{public}d", windowRet);
    }

    for (auto& info: infos) {
        if (!info) {
            continue;
        }
        if (info->windowMetaInfo.windowMode == OHOS::Rosen::WindowMode::WINDOW_MODE_FLOATING &&
            info->windowMetaInfo.windowType == OHOS::Rosen::WindowType::WINDOW_TYPE_APP_MAIN_WINDOW) {
                auto closeRet = windowManagerLite.CloseTargetFloatWindow(info->windowMetaInfo.bundleName);
                TAG_LOGI(AAFwkTag::ASSESSMENT, "assessment closewindow bundlename: %{public}s, ret:%{public}d",
                    info->windowMetaInfo.bundleName.c_str(), closeRet);
            }
    }
}
}  // namespace AAFwk
}  // namespace OHOS
