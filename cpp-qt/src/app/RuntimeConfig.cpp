#include "RuntimeConfig.h"

AccessSamplingConfig AccessSamplingConfig::fromJson(const QJsonObject &object) {
    AccessSamplingConfig config;
    config.enabled = object.value("enabled").toBool(false);
    config.timeColumn = object.value("timeColumn").toString().trimmed();
    config.intervalHours = object.value("intervalHours").toInt(0);
    config.strategy = object.value("strategy").toString().trimmed();
    config.matchColumn = object.value("matchColumn").toString().trimmed();
    config.matchValue = object.value("matchValue");
    config.resetColumn = object.value("resetColumn").toString().trimmed();
    config.resetValue = object.value("resetValue");
    return config;
}

QJsonObject AccessSamplingConfig::toJson() const {
    QJsonObject object;
    object["enabled"] = enabled;
    object["timeColumn"] = timeColumn;
    object["intervalHours"] = intervalHours;
    object["strategy"] = strategy;
    if (!matchColumn.isEmpty()) {
        object["matchColumn"] = matchColumn;
        object["matchValue"] = matchValue;
    }
    if (!resetColumn.isEmpty()) {
        object["resetColumn"] = resetColumn;
        object["resetValue"] = resetValue;
    }
    return object;
}

bool AccessSamplingConfig::isValid(QString *errorMessage) const {
    if (!enabled) {
        return true;
    }
    if (timeColumn.trimmed().isEmpty()) {
        if (errorMessage) *errorMessage = "accessRule.sampling.timeColumn is required";
        return false;
    }
    if (intervalHours <= 0) {
        if (errorMessage) *errorMessage = "accessRule.sampling.intervalHours must be greater than zero";
        return false;
    }
    if (strategy != "last" && strategy != "segment_interval_last_match") {
        if (errorMessage) *errorMessage = "accessRule.sampling.strategy currently supports only last or segment_interval_last_match";
        return false;
    }
    if (strategy == "segment_interval_last_match") {
        if (matchColumn.trimmed().isEmpty()) {
            if (errorMessage) *errorMessage = "accessRule.sampling.matchColumn is required for segment_interval_last_match";
            return false;
        }
        if (matchValue.isUndefined() || matchValue.isNull()) {
            if (errorMessage) *errorMessage = "accessRule.sampling.matchValue is required for segment_interval_last_match";
            return false;
        }
        if (!resetColumn.trimmed().isEmpty() && (resetValue.isUndefined() || resetValue.isNull())) {
            if (errorMessage) *errorMessage = "accessRule.sampling.resetValue is required when resetColumn is set";
            return false;
        }
    }
    if (strategy == "last" && (!matchColumn.trimmed().isEmpty() || !resetColumn.trimmed().isEmpty())) {
        if (errorMessage) *errorMessage = "accessRule.sampling match/reset columns require segment_interval_last_match";
        return false;
    }
    return true;
}

AccessRuleConfig AccessRuleConfig::fromJson(const QJsonObject &object) {
    AccessRuleConfig config;
    config.tableName = object.value("tableName").toString().trimmed();
    const QJsonArray columns = object.value("monitorColumns").toArray();
    for (const QJsonValue &value : columns) {
        const QString column = value.toString().trimmed();
        if (!column.isEmpty()) {
            config.monitorColumns.append(column);
        }
    }
    config.maxRows = object.value("maxRows").toInt(1000);
    if (object.value("sampling").isObject()) {
        config.sampling = AccessSamplingConfig::fromJson(object.value("sampling").toObject());
    }
    return config;
}

QJsonObject AccessRuleConfig::toJson() const {
    QJsonObject object;
    object["tableName"] = tableName;
    QJsonArray columns;
    for (const QString &column : monitorColumns) {
        columns.append(column);
    }
    object["monitorColumns"] = columns;
    object["maxRows"] = maxRows;
    if (sampling.enabled) {
        object["sampling"] = sampling.toJson();
    }
    return object;
}

bool AccessRuleConfig::isValid(QString *errorMessage) const {
    if (tableName.trimmed().isEmpty()) {
        if (errorMessage) *errorMessage = "accessRule.tableName is required";
        return false;
    }
    if (monitorColumns.size() != 1 || monitorColumns.first().trimmed().isEmpty()) {
        if (errorMessage) *errorMessage = "accessRule.monitorColumns must contain exactly one column";
        return false;
    }
    if (maxRows <= 0) {
        if (errorMessage) *errorMessage = "accessRule.maxRows must be greater than zero";
        return false;
    }
    if (!sampling.isValid(errorMessage)) {
        return false;
    }
    return true;
}

DeviceConfig DeviceConfig::fromJson(const QJsonObject &object) {
    DeviceConfig config;
    config.deviceId = object.value("deviceId").toInt();
    config.deviceCode = object.value("deviceCode").toString();
    config.deviceName = object.value("deviceName").toString();
    config.pluginId = object.value("pluginId").toInt();
    config.pluginName = object.value("pluginName").toString();
    config.pluginVersion = object.value("pluginVersion").toString().trimmed();
    config.pluginFileHash = object.value("pluginFileHash").toString().trimmed();
    config.watchPath = object.value("watchPath").toString();
    config.watchFilePattern = object.value("watchFilePattern").toString().trimmed();
    config.fileType = object.value("fileType").toString();
    config.stableSeconds = object.value("stableSeconds").toInt(2);
    config.enabled = object.value("enabled").toBool(true);
    config.recursive = object.value("recursive").toBool(false);
    config.maxDepth = object.value("maxDepth").toInt(0);
    config.accessMode = object.value("accessMode").toString("table_delta");
    config.accessFirstRunPolicy = object.value("accessFirstRunPolicy").toString("start_from_latest");
    config.localParseMode = object.value("mode").toString() == "local";
    if (config.localParseMode) {
        config.localTimeColumn = object.value("timeColumn").toString().trimmed();
        config.localTieBreakerColumn = object.value("tieBreakerColumn").toString("ID").trimmed();
        config.localSampleLayout = object.value("sampleLayout").toString().trimmed();
    }
    const QJsonArray accessRule = object.value("accessRule").toArray();
    for (const QJsonValue &value : accessRule) {
        if (value.isObject()) {
            config.accessRules.append(AccessRuleConfig::fromJson(value.toObject()));
        }
    }
    return config;
}

bool DeviceConfig::isValid(QString *errorMessage) const {
    if (deviceId <= 0) {
        if (errorMessage) *errorMessage = "deviceId must be greater than zero";
        return false;
    }
    if (watchPath.trimmed().isEmpty()) {
        if (errorMessage) *errorMessage = "watchPath is required";
        return false;
    }
    if (fileType.trimmed().isEmpty()) {
        if (errorMessage) *errorMessage = "fileType is required";
        return false;
    }
    if (watchFilePattern.contains('/') || watchFilePattern.contains('\\')) {
        if (errorMessage) *errorMessage = "watchFilePattern must be a file name or wildcard without path separators";
        return false;
    }
    if (stableSeconds <= 0) {
        if (errorMessage) *errorMessage = "stableSeconds must be greater than zero";
        return false;
    }
    if (maxDepth < 0) {
        if (errorMessage) *errorMessage = "maxDepth must be greater than or equal to zero";
        return false;
    }
    if (fileType.compare("access", Qt::CaseInsensitive) == 0) {
        if (localParseMode) {
            if (pluginId <= 0) {
                if (errorMessage) *errorMessage = "pluginId is required for local access parsing";
                return false;
            }
            if (pluginVersion.isEmpty() || pluginFileHash.isEmpty()) {
                if (errorMessage) *errorMessage = "pluginVersion and pluginFileHash are required for local access parsing";
                return false;
            }
            if (localTimeColumn.isEmpty()) {
                if (errorMessage) *errorMessage = "timeColumn is required for local access parsing";
                return false;
            }
            if (localTieBreakerColumn.isEmpty()) {
                if (errorMessage) *errorMessage = "tieBreakerColumn is required for local access parsing";
                return false;
            }
            if (localSampleLayout != "row_per_sample" && localSampleLayout != "table_per_sample") {
                if (errorMessage) *errorMessage = "sampleLayout must be row_per_sample or table_per_sample";
                return false;
            }
            return true;
        }
        if (accessMode != "table_delta" && accessMode != "new_file") {
            if (errorMessage) *errorMessage = "accessMode must be table_delta or new_file";
            return false;
        }
        if (accessFirstRunPolicy != "export_all" && accessFirstRunPolicy != "start_from_latest") {
            if (errorMessage) *errorMessage = "accessFirstRunPolicy must be export_all or start_from_latest";
            return false;
        }
        if (accessRules.isEmpty()) {
            if (errorMessage) *errorMessage = "accessRule is required when fileType is access";
            return false;
        }
        for (int index = 0; index < accessRules.size(); ++index) {
            QString ruleError;
            if (!accessRules[index].isValid(&ruleError)) {
                if (errorMessage) *errorMessage = QString("invalid accessRule %1: %2").arg(index).arg(ruleError);
                return false;
            }
        }
    }
    return true;
}

RuntimeConfig RuntimeConfig::fromJson(const QJsonObject &object, QString *errorMessage) {
    RuntimeConfig config;
    config.configVersion = object.value("configVersion").toInt();
    config.heartbeatIntervalSeconds = object.value("heartbeatIntervalSeconds").toInt(30);
    if (config.heartbeatIntervalSeconds <= 0) {
        config.heartbeatIntervalSeconds = 30;
    }

    const QJsonArray items = object.value("items").toArray();
    for (int index = 0; index < items.size(); ++index) {
        DeviceConfig device = DeviceConfig::fromJson(items[index].toObject());
        QString deviceError;
        if (!device.isValid(&deviceError)) {
            if (errorMessage) {
                *errorMessage = QString("invalid config item %1: %2").arg(index).arg(deviceError);
            }
            return {};
        }
        config.devices.append(device);
    }
    return config;
}

QJsonArray RuntimeConfig::toJsonArray() const {
    QJsonArray array;
    for (const DeviceConfig &device : devices) {
        QJsonObject object;
        object["deviceId"] = device.deviceId;
        object["deviceCode"] = device.deviceCode;
        object["deviceName"] = device.deviceName;
        object["pluginId"] = device.pluginId;
        object["pluginName"] = device.pluginName;
        object["pluginVersion"] = device.pluginVersion;
        object["pluginFileHash"] = device.pluginFileHash;
        object["watchPath"] = device.watchPath;
        object["watchFilePattern"] = device.watchFilePattern;
        object["fileType"] = device.fileType;
        object["stableSeconds"] = device.stableSeconds;
        object["enabled"] = device.enabled;
        object["recursive"] = device.recursive;
        object["maxDepth"] = device.maxDepth;
        if (device.fileType.compare("access", Qt::CaseInsensitive) == 0) {
            if (device.localParseMode) {
                object["mode"] = "local";
                object["timeColumn"] = device.localTimeColumn;
                object["tieBreakerColumn"] = device.localTieBreakerColumn;
                object["sampleLayout"] = device.localSampleLayout;
            } else {
                object["accessMode"] = device.accessMode;
                object["accessFirstRunPolicy"] = device.accessFirstRunPolicy;
                QJsonArray accessRule;
                for (const AccessRuleConfig &rule : device.accessRules) {
                    accessRule.append(rule.toJson());
                }
                object["accessRule"] = accessRule;
            }
        }
        array.append(object);
    }
    return array;
}
