#include "okuflow/app/agent/recording_parameter_policy.hpp"
#include "okuflow/app/agent/parameter_registry.hpp"
#include "okuflow/app/agent/control_schema.hpp"
#include <QJsonDocument>

namespace okuflow::agent {
ControlPlan PrepareRecordingPreferencePatch(const std::map<Field,QJsonValue>& current,
    const QSet<QString>& microphones,const QJsonObject& patch,
    const RecordingPreferenceSession& session,bool recorderUnavailable) {
    ControlPlan plan;
    // Retained legacy metadata is not an alternate recording-resolution knob.
    // Reject even a no-op before planning any microphone stop or preference.
    if(HasReadOnlyRecordingPreference(patch)) {plan.error="unavailable";return plan;}
    const auto schema=QJsonDocument::fromJson(QByteArray::fromStdString(ParameterSetSchema(ParameterGroup::Recording))).object();
    if(patch.size()!=1 || !MatchesControlSchema(patch,schema)) {plan.error="invalid_argument";return plan;}
    const auto* parameter=FindParameter(patch.begin().key().toStdString());
    if(!parameter || parameter->field!=Field::RecordingMicrophone) {
        plan.error="invalid_argument";return plan;
    }
    const auto existing=current.find(parameter->field);
    if(existing==current.end()) {plan.error="unavailable";return plan;}
    const auto value=patch.begin().value();
    if(existing->second==value)return plan;
    if(recorderUnavailable) {plan.error="unavailable";return plan;}
    if(value!="none" && !microphones.contains(value.toString())) {plan.error="not_found";return plan;}
    if(!session.id.isEmpty()) {
        if(!session.stoppable) {plan.error="busy";return plan;}
        plan.targetIdentity=session.id;plan.startedAt=session.startedAt;
        plan.requiresRecording=true;plan.asynchronous=true;plan.terminalRecording=true;
    }
    plan.requiresApproval=true;plan.approvalDomain=ApprovalDomain::Configuration;
    plan.writes.push_back({parameter->field,value});
    return plan;
}

QString RecordingPreferenceFenceStatus(const RecordingPreferenceFence& expected,
    bool contextActive,bool recordingGrant,quint64 sourceEpoch,
    quint64 microphoneRevision,quint64 canvasRevision,const QString& liveSession,
    bool recordingActive,bool workerAbandoned,bool expired) {
    if(!contextActive || !recordingGrant)return "canceled";
    if(sourceEpoch!=expected.sourceEpoch || microphoneRevision!=expected.microphoneRevision ||
       canvasRevision!=expected.canvasRevision || (!liveSession.isEmpty() && liveSession!=expected.session))return "stale_state";
    if(workerAbandoned)return "unavailable";
    if(expired)return "timeout";
    return recordingActive?QStringLiteral("waiting"):QStringLiteral("ready");
}
} // namespace okuflow::agent
