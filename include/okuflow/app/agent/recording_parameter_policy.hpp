#pragma once
#include "okuflow/app/agent/app_control_service.hpp"
#include <QSet>

namespace okuflow::agent {
struct RecordingPreferenceSession {
    QString id, startedAt;
    bool stoppable{};
};
// Reject the entire patch before schema validation, even when a read-only
// value is unchanged. The service and direct planner must report the same error.
inline bool HasReadOnlyRecordingPreference(const QJsonObject& patch) {
    for(auto it=patch.begin();it!=patch.end();++it) {
        const auto* parameter=FindParameter(it.key().toStdString());
        if(parameter && parameter->group==ParameterGroup::Recording && parameter->access==ParameterAccess::UiOnly)
            return true;
    }
    return false;
}
// Pure microphone planning; deprecated canvas input is atomically rejected.
// Runtime provides opaque installed microphone handles
// and the exact current recording identity. No device or file is touched here.
ControlPlan PrepareRecordingPreferencePatch(const std::map<Field,QJsonValue>& current,
    const QSet<QString>& microphones, const QJsonObject& patch,
    const RecordingPreferenceSession& session = {}, bool recorderUnavailable = false);
struct RecordingPreferenceFence {
    quint64 sourceEpoch{}, microphoneRevision{}, canvasRevision{};
    QString session;
};
// The irreversible stop has already been requested. Only the preference writes
// are deferred, and must never run after authority or native-user state changes.
QString RecordingPreferenceFenceStatus(const RecordingPreferenceFence& expected,
    bool contextActive, bool recordingGrant, quint64 sourceEpoch,
    quint64 microphoneRevision, quint64 canvasRevision, const QString& liveSession,
    bool recordingActive, bool workerAbandoned, bool expired);
} // namespace okuflow::agent
