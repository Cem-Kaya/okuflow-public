#pragma once

#include "okuflow/common/codex_reasoning.hpp"
#include "okuflow/common/codex_json_rpc_process.hpp"
#include <QJsonArray>
#include <QSet>

namespace okuflow::codex {

// Picker discovery and per-message audio validation must see the same pages.
// Keep the aggregate bounded, including when a peer repeats a cursor.
inline void RequestModels(CodexJsonRpcProcess* rpc, CodexJsonRpcProcess::ReplyHandler done,
                          int timeout=-1, QString cursor={}, QJsonArray rows={}, QSet<QString> cursors={})
{
    QJsonObject params{{"limit",100},{"includeHidden",false}};
    if (!cursor.isEmpty()) params["cursor"]=cursor;
    rpc->SendRequest("model/list",params,
        [rpc,done=std::move(done),timeout,rows=std::move(rows),cursors=std::move(cursors)]
        (const QJsonObject& result,const QJsonObject& error) mutable {
            if (!error.isEmpty()) { done({},error); return; }
            const auto incoming=result.value("data").toArray();
            const auto next=result.value("nextCursor");
            const auto key=next.toString();
            if (!result.value("data").isArray() || rows.size()+incoming.size()>512 ||
                (!next.isUndefined() && !next.isNull() && !next.isString()) ||
                key.size()>2048 || cursors.contains(key) || (!key.isEmpty() && cursors.size()>=7)) {
                done({},{{"code",-32603}});
                return;
            }
            for (const auto& model : incoming)
                if (!model.toObject().value("hidden").toBool()) rows.append(model);
            if (key.isEmpty()) { done({{"data",rows}},{}); return; }
            cursors.insert(key);
            RequestModels(rpc,std::move(done),timeout,key,std::move(rows),std::move(cursors));
        },timeout);
}
} // namespace okuflow::codex
