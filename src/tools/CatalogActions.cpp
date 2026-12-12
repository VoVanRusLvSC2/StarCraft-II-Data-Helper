#include "CatalogActions.h"
#include "core/BackupManager.h"
#include "core/ConfigManager.h"
#include "core/DataCollectionAliasMapper.h"
#include "core/FolderAnalyzer.h"
#include "core/ExternalConsumerSafetyPolicy.h"
#include "core/XmlLoader.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <pugixml.hpp>
#include <sstream>
#include <stdexcept>

namespace {
void require(bool ok, const QString &reason) {
    if (!ok) throw std::runtime_error(reason.toUtf8().constData());
}

QString entryOf(const DataNode &node) {
    return DataCollectionAliasMapper().aliasFor(node, {}, UnitFamilyRole::Other);
}

bool localRecord(const AnalysisResult &data, const DataNode &node) {
    const QString file = QDir(data.rootFolder).relativeFilePath(node.sourceFile);
    return node.parentNode == "Catalog" && !node.id.isEmpty()
        && file.startsWith("Base.SC2Data/GameData/", Qt::CaseInsensitive);
}

QStringList selection(const QJsonObject &request) {
    QStringList result;
    const auto value = request.value("objects");
    require(value.isUndefined() || value.isArray(), "objects must be an array of Catalog,ID strings.");
    for (const auto &item : value.toArray()) {
        const QString key = item.toString();
        require(key.count(',') == 1 && !key.startsWith(',') && !key.endsWith(','), "Expected Catalog,ID.");
        if (!result.contains(key)) result.append(key);
    }
    return result;
}

QJsonObject removeUnused(const AnalysisResult &data, const QSet<QString> &whitelist,
                         const QStringList &selected, bool apply) {
    const auto permission = canApplyDestructiveChanges(data);
    QSet<QString> collectionMembers;
    for (const auto &node : data.nodes) {
        if (!localRecord(data,node) || !node.elementName.startsWith("CDataCollection")) continue;
        pugi::xml_document doc;
        QString error;
        const bool parsed=XmlLoader().loadDocument(node.serializedXml.toUtf8(),&doc,&error);
        require(parsed,error);
        for (auto record : doc.document_element().children("DataRecord"))
            collectionMembers.insert(QString::fromUtf8(record.attribute("Entry").value()).trimmed().toCaseFolded());
    }
    QJsonArray safe;
    QHash<QString,QVector<int>> byEntry;
    for (const auto &candidate : data.unusedCandidates) {
        const auto &node = data.nodes.at(candidate.nodeIndex);
        if (!localRecord(data,node) || candidate.state != CandidateState::Safe
            || (candidate.usageState != UsageState::Disconnected && candidate.usageState != UsageState::UnusedSubgraph)) continue;
        const QString key = entryOf(node);
        if (key.isEmpty() || collectionMembers.contains(key.toCaseFolded())) continue;
        byEntry[key].append(candidate.nodeIndex);
        safe.append(key);
    }
    QVector<int> rows;
    for (const auto &key : selected) {
        require(byEntry.value(key).size()==1, "Missing, ambiguous or protected unused object: "+key);
        rows.append(byEntry.value(key).first());
    }
    QStringList changed;
    QString backup, error;
    int removed=0, skipped=0;
    if (apply) {
        require(permission.allowed, destructiveOperationPermissionText(permission));
        require(!rows.isEmpty(), "Select at least one safe object to remove.");
        const bool ok = FolderAnalyzer().applySelectedChanges(data,rows,data.rootFolder,whitelist,&backup,
                                                              &error,&changed,&removed,&skipped);
        require(ok,error);
    }
    QJsonArray paths;
    for (const auto &name : changed)
        paths.append(QDir::isAbsolutePath(name) ? QDir(data.rootFolder).relativeFilePath(name) : name);
    return {{"candidates",safe},{"allowed",permission.allowed && !data.externalConsumersUnknown},{"reason",data.externalConsumersUnknown ? QStringLiteral("External consumers are unknown.") : permission.reason},
            {"changed",paths},{"removed",removed},{"skipped",skipped},{"backup",backup}};
}

QJsonObject addMembers(const AnalysisResult &data, const QString &id, const QStringList &selected, bool apply) {
    require(!id.isEmpty() && !selected.isEmpty(),"Select a collection and at least one member.");
    QVector<int> targets;
    QHash<QString,int> declarations;
    for (int i=0;i<data.nodes.size();++i) {
        const auto &node=data.nodes[i];
        if (!localRecord(data,node)) continue;
        ++declarations[entryOf(node)];
        if (node.id==id && node.elementName.startsWith("CDataCollection")
            && !node.elementName.startsWith("CDataCollectionPattern")) targets.append(i);
    }
    require(targets.size()==1,"Expected one active local Data Collection with ID "+id);
    const auto &target=data.nodes[targets.first()];
    const QString relative=QDir(data.rootFolder).relativeFilePath(target.sourceFile);
    for (const auto &key : selected) {
        require(declarations.value(key)==1,"Missing or ambiguous active member: "+key);
        require(key!=entryOf(target),"A collection cannot contain itself.");
    }
    QString error;
    pugi::xml_document doc;
    const bool parsed=XmlLoader().loadDocument(data.sourceXmlByFile.value(target.sourceFile).toUtf8(),&doc,&error);
    require(parsed,error);
    const auto collection=doc.child("Catalog").find_child_by_attribute(target.elementName.toUtf8().constData(),
                                                                       "id",id.toUtf8().constData());
    require(bool(collection),"Collection XML location changed.");
    auto writable=collection;
    QStringList added;
    for (const QString &key : selected) {
        const auto bytes=key.toUtf8();
        if (collection.find_child_by_attribute("DataRecord","Entry",bytes.constData())) continue;
        writable.append_child("DataRecord").append_attribute("Entry").set_value(bytes.constData());
        added.append(key);
    }
    QJsonArray changed;
    QString backup;
    if (apply && !added.isEmpty()) {
        for (const auto &revision : data.sourceRevisions) {
            const bool fresh=sourceRevisionMatches(revision,&error);
            require(fresh,error);
        }
        std::ostringstream stream;
        doc.save(stream,"    ",pugi::format_default,pugi::encoding_utf8);
        const auto saved=BackupManager().applyFolderTransaction(data.rootFolder,
            {{relative,QByteArray::fromStdString(stream.str()),false}},data.analysisReportText,
            "Add DataRecord entries to "+id);
        require(saved.success,saved.error);
        backup=saved.backupFolder;
        changed.append(relative);
    }
    return {{"collection",id},{"file",relative},{"added",QJsonArray::fromStringList(added)},
            {"changed",changed},{"backup",backup}};
}
}

int runCatalogAction(const QStringList &args, QTextStream &out, QTextStream &err) {
    try {
        require(args.size()==4 && QFileInfo(args[2]).isDir(),
                "Usage: SC2DataCollectionProbe --catalog-action <component-folder> <request.json>");
        QFile file(args[3]);
        require(file.open(QIODevice::ReadOnly),"Cannot read request.");
        const auto doc=QJsonDocument::fromJson(file.readAll());
        require(doc.isObject(),"Expected a JSON request.");
        const auto request=doc.object();
        require(!request.contains("dryRun") || request.value("dryRun").isBool(),"dryRun must be boolean.");
        const bool apply=!request.value("dryRun").toBool(true);
        const QString action=request.value("action").toString();
        require(action=="unused" || action=="collectionAdd","Unknown catalog action.");
        const QStringList selected=selection(request);
        const QString folder=QDir(args[2]).absolutePath();
        require(QDir(folder+"/Base.SC2Data/GameData").exists(),"Open an extracted map or mod component folder.");
        ConfigManager config;
        QString error;
        if (action=="unused") {
            QDir resources(QCoreApplication::applicationDirPath()+"/resources/config");
            if (!resources.exists()) resources=QDir(QCoreApplication::applicationDirPath()+"/../resources/config");
            const bool loaded=config.load(resources.filePath("rules.json"),resources.filePath("whitelist.json"),&error);
            require(loaded,error);
        }
        AnalysisResult data;
        const bool analyzed=FolderAnalyzer().analyzeFolder(folder,config.whitelistIds(),&data,&error);
        require(analyzed,error);
        if (action=="unused" && sourceMayHaveExternalConsumers(folder)) {
            data.externalConsumersUnknown=true;
            applyExternalConsumerSafety(&data);
        }
        QJsonObject result=action=="unused" ? removeUnused(data,config.whitelistIds(),selected,apply)
            : addMembers(data,request.value("collection").toString(),selected,apply);
        result.insert("dryRun",!apply);
        out << QString::fromUtf8(QJsonDocument(result).toJson(QJsonDocument::Compact)) << '\n';
        return 0;
    } catch (const std::exception &error) {
        err << QString::fromUtf8(error.what()) << '\n';
        return 4;
    }
}
