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

#ifndef OHOS_ASSESSMENT_SERVICE_H
#define OHOS_ASSESSMENT_SERVICE_H

#include <mutex>
#include <string>
#include <vector>
#include <condition_variable>
#include <thread>
#include <chrono>
#include <functional>
#include <atomic>

#include "event_runner.h"
#include "event_handler.h"
#include "assessment_error_code.h"
#include "assessment_service_stub.h"
#include "assessment_event_manager.h"
#include "assessment_event_publisher.h"
#include "env_checker.h"
#include "process_controller.h"
#include <input_manager.h>
#include "assessment_service_app_state_cb.h"
#include "power_mgr_client.h"

namespace OHOS {
namespace AAFwk {

struct AssessmentConfig {
    uint32_t duration = 0;
    uint32_t examId = 0;
    uint64_t examStartTime = 0;
    std::vector<std::string> allowedApps;
};

enum class AssessmentExamStatus : uint32_t {
    IDLE = 0,
    CONFIRMING = 1,
    ACTIVE = 2,
};

class AssessmentService : public AssessmentServiceStub,
                          public std::enable_shared_from_this<AssessmentService> {
public:
    AssessmentService();
    virtual ~AssessmentService();

    static sptr<AssessmentService> GetInstance();

    bool Init();

    ErrCode Begin(const sptr<IRemoteObject> &token, uint32_t duration,
                  const std::vector<std::string> &allowedApps,
                  const sptr<IRemoteObject> &callback, int32_t &errCode) override;
    ErrCode End(const sptr<IRemoteObject> &token, int32_t &errCode) override;
    ErrCode IsActive(bool &isActive, int32_t &errCode) override;
    ErrCode GetConfiguration(
        uint32_t &duration, std::vector<std::string> &allowedApps, int32_t &errCode) override;
    ErrCode DownloadARModel() override;
    ErrCode DownloadARModelWithCallback(const sptr<IRemoteObject>& modelStatusCb, int32_t& modelStatus) override;
    ErrCode LoadModel(int32_t& ret) override;
    ErrCode UnloadModel(int32_t& ret) override;
    ErrCode Infer(int inputFd, int32_t inputSize, int& outputFd, int32_t& outputSize, int32_t& ret) override;
    ErrCode SetPid(int32_t pid) override;
    ErrCode SetTokenid(uint32_t tokenid) override;

    void OnRemoteDied(const wptr<OHOS::IRemoteObject> &remoteObject);

    void NotifyBegin(int32_t code, const std::string &message);
    void NotifyInterrupted(int32_t reason, const std::string &message);
    void NotifyEnd();

    void LoadState();
    bool SaveState();
    bool ClearState();

    void DoLoop();
    void DispatchEvent(const OHOS::EventFwk::CommonEventData& data);
    void OnSwitchEvent(std::shared_ptr<OHOS::MMI::SwitchEvent> event);
    void OnExternalScreenConnected();

    bool GetEnvCheckResult();

    EnterExamParam BuildEnterExamParamLockUnsafe();
    ExitExamParam BuildExitExamParamLockUnsafe();
private:
    void ConfigCurrentSession(const sptr<IRemoteObject> &token, uint32_t duration,
                              const std::vector<std::string> &allowedApps,
                              const sptr<IRemoteObject> &callback);
    bool CheckBeginPreconditions(const sptr<IRemoteObject> &token, uint32_t duration,
                                 const std::vector<std::string> &allowedApps,
                                 const sptr<IRemoteObject> &callback, int32_t &errCode);
    bool CheckEndPreconditionsLocked(const sptr<IRemoteObject> &token, int32_t &errCode);
    void CleanupCurrentSession();
    bool InitSubsystems();

    int32_t InvokeSystemDialog();
    int32_t ComputeNextTaskTimeoutLockedUnsafe();
    void CheckEndpointAndExecuteTaskLockedUnsafe();
    bool UpdateState();
    void Quit();
    void Destroy();

    bool SubscribeCommonEvent();
    void UnsubscribeCommonEvent();
    void PostCommonEventForSystemDialog(const std::string &ticket);
    void HandleBegin(const std::string &ticket, uint32_t operation);
    void ConfirmationBeginLockedUnsafe();
    // Reports an environment check failure of the current session: notifies the
    // caller with the shared ENV_ANOMALY code plus a message that tells the concrete
    // cause apart, publishes the matching trace event and tears the session down.
    void EnvCheckFailedLockedUnsafe(const std::string &failReason);
    void CancelBeginLockedUnsafe();
    void TimeoutLockedUnsafe();
    ErrCode EnterKioskModeLockedUnsafe();
    ErrCode ExitKioskModeLockedUnsafe();
    void AppDieHandle(const std::string &bundleName, int32_t pid);
    void AppDieLockedUnsafe();
    void EnvAnomalyLockedUnsafe();
    void RemarkSaIdleLockedUnsafe();
    void CheckAndHandleSaIdleLockedUnsafe(int32_t delta);
    void BeginDialogSystemError(const std::string &ticket);
    std::shared_ptr<PowerMgr::RunningLock> powerRunningLocker_;
    bool RestrictScreenOff(bool enable);
    std::vector<std::string> GetKioskAppList();
    void CleanAndResetKioskStatus();
    void CloseForegroundFloatingWindow();

    static std::mutex mutex_;
    static sptr<AssessmentService> instance_;
    std::shared_ptr<AppExecFwk::EventRunner> eventRunner_;
    std::shared_ptr<AppExecFwk::EventHandler> eventHandler_;

    bool isActive_ = false;
    sptr<IRemoteObject> callerToken_;
    sptr<IRemoteObject> callback_;
    AssessmentConfig currentConfig_;
    uint64_t endpointCheckPoint_ = 0;
    AssessmentExamStatus examStatus_ = AssessmentExamStatus::IDLE;
    std::string ticket_;
    std::string bundleName_;
    int32_t callingUid_ = 0;
    int32_t callingPid_ = 0;
    uint64_t accumulateIdleTime_ = 0;
    // Result of the environment check that the current session was admitted with.
    // Cached instead of re-running the check when the trace event is built, so the
    // reported value is the one the admission decision was actually based on, and
    // so building the event never re-enters the blocking checks under mutexSa_.
    // Atomic because GetEnvCheckResult() reads it without taking mutexSa_, which is
    // what keeps it safe to call from a path that already holds that lock.
    std::atomic<bool> envCheckResult_ = false;

    std::mutex mutexSa_;
    std::condition_variable condSa_;
    std::atomic<bool> running_ = false;
    std::thread thread_;

    std::shared_ptr<AssessmentEventObserver> assessmentEventObserver_;
    sptr<AAFwk::AssessmentServiceAppStateCb> appStateObserver_;
    EnvChecker envChecker_;
    ProcessController processController_;

    DISALLOW_COPY_AND_MOVE(AssessmentService);
    int32_t switchId_ = -1;

    bool isWaittingAncoActive_ = false;
    void RestrictAncoApp();
    static void AncoStateChangeCallback(const char *key, const char *value, void *context);

    class ExamDeathRecipient : public OHOS::IRemoteObject::DeathRecipient {
    public:
        ExamDeathRecipient(sptr<AssessmentService> service) : service_(service) {}
        void OnRemoteDied(const wptr<IRemoteObject> &remoteObject) override;
    private:
        wptr<AssessmentService> service_;
    };

    sptr<OHOS::IRemoteObject::DeathRecipient> examDeathRecipient_;

    #ifdef ASSESSMENT_SERVICE_EMULATOR
    bool is_emulator = true;
    #else
    bool is_emulator = false;
    #endif
};
} // namespace AAFwk
} // namespace OHOS
#endif // OHOS_ASSESSMENT_SERVICE_H
