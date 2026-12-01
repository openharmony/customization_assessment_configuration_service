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

#ifndef OHOS_AAFWK_ASSESSMENT_ENV_CHECKER_H
#define OHOS_AAFWK_ASSESSMENT_ENV_CHECKER_H

#include <atomic>
#include <memory>
#include <string>

#include "extension_loader.h"

namespace OHOS {
namespace AAFwk {

/**
 * @class EnvChecker
 * @brief Environment security checker for assessment scenarios.
 *
 * EnvChecker verifies whether the current device environment is safe before
 * starting an assessment. It performs a series of checks including screen
 * recording/casting detection, multi-screen detection, in-call detection,
 * and PC virtual-machine detection.
 *
 * The check logic is organized as follows:
 * 1. IsScreenRecording  - Detects a running or paused screen recording through
 *                        ScreenCaptureMonitor::IsScreenCaptureWorking(), which
 *                        returns the pid list of the processes holding a capture.
 *                        - DisplayManager::IsCaptured() cannot serve here: on PC it
 *                          reports false while a recording is paused, which allowed a
 *                          paused recorder to enter the assessment unnoticed.
 *                        - The monitor adds a pid only when a capture starts and
 *                          drops it only when the capture stops, so a paused capture
 *                          stays listed.
 * 2. IsScreenCasting    - Detects screen casting through DisplayManager::IsCaptured().
 *                        - Kept separate from recording so the trace event can tell
 *                          the two apart. The earlier soft-bus remote-device query is
 *                          still gone: querying remote devices caused problems of its
 *                          own and IsCaptured() already covers casting.
 * 3. IsMultiScreen      - Detects non built-in (external/virtual) screens via ScreenManager.
 *                        - Only checked when screen count > 1 (some devices have no built-in screen).
 * 4. IsInCall           - Detects active phone call via CallManagerClient.
 * 5. IsPcDevice         - Checks if the device type is "2in1" (PC form factor).
 *    `-- IsVirtualMachine - Delegates to ExtensionLoader for closed-source VM check.
 *
 * All checks must pass (return true from CheckAll) for the assessment to proceed.
 * Any single failure causes CheckAll to return false immediately.
 *
 * @note Heavyweight dependencies (extension loader, CallManager) are initialized
 *       once via Init() at service startup rather than lazily on each check. If a
 *       dependency fails to initialize, the corresponding check is skipped (fails
 *       open) and a warning is logged. Nothing here may hard-depend on the
 *       closed-source extension: some devices do not ship it.
 */
class EnvChecker {
public:
    EnvChecker();
    ~EnvChecker() = default;

    /**
     * @brief Initialize heavyweight dependencies: the closed-source extension
     *        loader and CallManager. Intended to be called once at service startup.
     *
     * A false return only means CallManager is unavailable, so IsInCall() will be
     * skipped. Callers must not treat it as fatal: the SA has to start on devices
     * without telephony and without the closed-source extension alike.
     * @return true if CallManager initialized; false otherwise (non-fatal).
     */
    bool Init();

    /**
     * @brief Run all environment checks sequentially.
     * @param failReason Filled with the reason of the first failed check, using the
     *                   vocabulary declared in assessment_fail_reason.h. Left
     *                   untouched when every check passes. The reason is forwarded
     *                   verbatim to the trace event and translated into the callback
     *                   message, so a single AssessmentErrorCode::ENV_ANOMALY code
     *                   can still carry the concrete cause.
     * @return true if all checks pass, false if any check fails.
     */
    bool CheckAll(std::string &failReason);

    /**
     * @brief Detect non built-in (external/virtual) screens via ScreenManager.
     *
     * Exposed so that the screen-hotplug listener can re-run exactly the same
     * judgement used before the assessment starts, including the "screen count
     * <= 1" exemption for devices that have no built-in screen.
     * @return true if an external screen is present, false otherwise.
     */
    bool IsMultiScreen();

    /**
     * @brief Check anco state.
     * @return true if anco awake successfully, false otherwise.
     */
    bool AwakeAnco();

    /**
     * @brief Restrict anco app.
     * @return true if anco app restrict successfully, false otherwise.
     */
    bool RestrictAncoApp();

    bool FetchWaiverAppList(std::vector<std::string> &allowedApps);

private:
    bool InitCallManager();
    bool IsScreenRecording();
    bool IsScreenCasting();
    bool IsInCall();
    bool IsPcDevice();
    bool IsVirtualMachine(std::string &failReason);
    bool IsEdmAdminPresent();

    // Atomic because Init() runs on the service startup thread while the
    // check methods may run concurrently on IPC threads.
    std::atomic<bool> callManagerInited_ = false;

    std::unique_ptr<ExtensionLoader> loader_;
};

} // namespace AAFwk
} // namespace OHOS
#endif // OHOS_AAFWK_ASSESSMENT_ENV_CHECKER_H
