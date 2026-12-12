#include "core/FamilyLayout.h"
#include "core/DataCollectionAliasMapper.h"
#include "core/GameDataIncludeManifest.h"
#include "core/XmlParsePolicy.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QXmlStreamWriter>
#include <sstream>

namespace {
const QString base = QStringLiteral("GameData/base.xml");
const QString manifest = QStringLiteral("GameData.xml");

QString familyPath(const UnitFamily &family, QSet<QString> &used)
{
    QString stem = family.rootId;
    stem.replace(QRegularExpression(QStringLiteral("[^\\p{L}\\p{N}_@-]"),
        QRegularExpression::UseUnicodePropertiesOption), QStringLiteral("_"));
    stem.truncate(64);
    static const QRegularExpression reserved(QStringLiteral("^(CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])$"),
                                             QRegularExpression::CaseInsensitiveOption);
    if (reserved.match(stem).hasMatch()) stem.prepend('_');
    QString name = stem;
    for (int i = 2; used.contains(name.toCaseFolded()); ++i)
        name = stem + '_' + QString::number(i);
    used.insert(name.toCaseFolded());
    return QStringLiteral("GameData/%1/%2/%2.xml").arg(dataCollectionEntityTypeName(family.entityType), name);
}

QByteArray fragment(pugi::xml_node node)
{
    std::ostringstream stream;
    node.print(stream, "    ", pugi::format_default, pugi::encoding_utf8, 1);
    return QByteArray::fromStdString(stream.str());
}
}

FamilyLayout planFamilyLayout(const AnalysisResult &analysis, const QVector<UnitFamily> &families)
{
    FamilyLayout result;
    auto fail = [](const QString &message) {
        FamilyLayout failed;
        failed.error = message;
        return failed;
    };
    if (analysis.sourceChangedDuringAnalysis || !analysis.unreadableSources.isEmpty())
        return fail(QStringLiteral("Source changed or could not be read. Analyze again."));
    for (const auto &failure : analysis.parseErrors) {
        if (QDir::fromNativeSeparators(failure.filePath).contains("GameData/", Qt::CaseInsensitive)
            || failure.filePath.endsWith("GameData.xml", Qt::CaseInsensitive))
            return fail("Cannot read catalog: " + failure.filePath);
    }
    QMap<QString, QString> sources;
    const QDir root(analysis.rootFolder);
    for (auto it = analysis.sourceXmlByFile.cbegin(); it != analysis.sourceXmlByFile.cend(); ++it) {
        QString path = QDir::fromNativeSeparators(it.key());
        if (path.contains("::")) return fail(QStringLiteral("Open one map or mod at a time."));
        if (QDir::isAbsolutePath(path)) path = root.relativeFilePath(path);
        const QString prefix = QStringLiteral("Base.SC2Data/");
        if (path.startsWith(prefix, Qt::CaseInsensitive)) path.remove(0, prefix.size());
        else if (root.dirName().compare("Base.SC2Data", Qt::CaseInsensitive) != 0) continue;
        if (!path.startsWith("GameData/", Qt::CaseInsensitive)
            && path.compare(manifest, Qt::CaseInsensitive) != 0) continue;
        if (sources.contains(path.toCaseFolded())) return fail("Ambiguous path: " + path);
        sources.insert(path.toCaseFolded(), it.key());
    }
    QStringList paths = sources.keys();
    const QString includes = sources.value(manifest.toCaseFolded());
    if (!includes.isEmpty()) {
        QStringList issues;
        sc2dh::parseGameDataCatalogIncludes(analysis.sourceXmlByFile.value(includes).toUtf8(),
                                              includes, &paths, &issues);
        if (!issues.isEmpty()) return fail(issues.join('\n'));
    }
    QHash<QString, QVector<int>> indices;
    for (int i = 0; i < analysis.nodes.size(); ++i)
        if (analysis.nodes[i].parentNode == "Catalog") indices[analysis.nodes[i].sourceFile].append(i);

    QSet<QString> active;
    for (const auto &relative : paths) {
        const QString source = sources.value(relative.toCaseFolded());
        if (source.isEmpty()) return fail("Missing catalog: " + relative);
        active.insert(source);
    }

    // Only the export layout folds nested Foo_Bar and Foo@Bar families into Foo.
    // The existing collection builder keeps its independent typed roots.
    QHash<QString, QString> units, familyPaths;
    QSet<QString> used;
    QHash<int, QString> owners, roots;
    const auto selected = [&](const UnitFamily &family) {
        return !family.rootId.isEmpty() && family.rootNodeIndex >= 0
            && family.rootNodeIndex < analysis.nodes.size()
            && active.contains(analysis.nodes[family.rootNodeIndex].sourceFile);
    };
    for (const auto &family : families) {
        if (!selected(family) || family.entityType != DataCollectionEntityType::Unit) continue;
        const QString key = family.rootId.toCaseFolded();
        if (!units.contains(key)) units.insert(key, familyPath(family, used));
    }
    const auto unitPath = [&](const QString &key) {
        if (units.contains(key)) return units.value(key);
        for (auto i = key.size() - 1; i > 0; --i) {
            if (key[i] != '@' && key[i] != '_') continue;
            const auto match = units.constFind(key.left(i));
            if (match != units.cend()) return match.value();
        }
        return QString();
    };
    for (const UnitFamily &family : families) {
        if (!selected(family)) continue;
        const QString key = family.rootId.toCaseFolded();
        QString &path = familyPaths[key];
        if (path.isEmpty()) path = unitPath(key);
        if (path.isEmpty()) path = familyPath(family, used);
        roots.insert(family.rootNodeIndex, path);
        for (const auto &member : family.objects) {
            QString &owner = owners[member.nodeIndex];
            if (member.confidence.startsWith("Shared") || (!owner.isEmpty() && owner != path))
                owner = base;
            else owner = path;
        }
    }

    // Route all declarations of the same identity together in original include order.
    const auto identity = [](const QString &type, const QString &id) {
        const QString catalog = DataCollectionAliasMapper().catalogType(type);
        return (catalog.isEmpty() ? type : catalog) + QChar(31) + id.toCaseFolded();
    };
    QHash<QString, QString> identities;
    for (const auto &relative : paths) {
        const QString source = sources.value(relative.toCaseFolded());
        for (int index : indices.value(source)) {
            const auto &node = analysis.nodes[index];
            if (node.id.isEmpty()) continue;
            const QString key = identity(node.elementName, node.id);
            QString owner = roots.value(index, owners.value(index));
            if (owner.isEmpty()) owner = familyPaths.value(node.id.toCaseFolded());
            if (owner.isEmpty()) owner = unitPath(node.id.toCaseFolded());
            if (owner.isEmpty() || node.attributes.contains("default")) owner = base;
            if (!identities.contains(key) || identities.value(key) == owner)
                identities.insert(key, owner);
            else identities.insert(key, base);
        }
    }

    for (const auto &relative : paths) {
        const QString source = sources.value(relative.toCaseFolded());
        const QByteArray bytes = analysis.sourceXmlByFile.value(source).toUtf8();
        pugi::xml_document doc;
        if (!doc.load_buffer(bytes.constData(), bytes.size(), sc2dh::xmlParseFlags)
            || !doc.child("Catalog") || doc.child("Catalog").first_attribute())
            return fail("Unsupported catalog: " + source);
        QByteArray pending;
        QString last = base;
        for (auto node : doc.children()) {
            if (node.type() != pugi::node_element) pending += fragment(node);
            else if (node != doc.child("Catalog")) return fail("Multiple XML roots: " + source);
        }
        for (auto node : doc.child("Catalog").children()) {
            if (node.type() != pugi::node_element) {
                pending += fragment(node);
                continue;
            }
            const QString id = QString::fromUtf8(node.attribute("id").value());
            last = identities.value(identity(QString::fromUtf8(node.name()), id), base);
            result.files[last] += pending + fragment(node);
            pending.clear();
            ++result.counts[last];
        }
        if (!pending.isEmpty()) {
            result.files[last] += pending;
            if (!result.counts.contains(last)) result.counts.insert(last, 0);
        }
    }
    if (result.counts.isEmpty()) return fail("No active catalogs found under Base.SC2Data/GameData.");
    QStringList ordered = result.files.keys();
    if (ordered.removeOne(base)) ordered.prepend(base);
    QByteArray xml;
    QXmlStreamWriter writer(&xml);
    writer.setAutoFormatting(true);
    writer.writeStartDocument();
    writer.writeStartElement("Includes");
    for (const QString &path : ordered) {
        result.files[path].prepend("<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<Catalog>\n").append("</Catalog>\n");
        writer.writeEmptyElement("Catalog");
        writer.writeAttribute("path", path);
    }
    writer.writeEndElement();
    writer.writeEndDocument();
    result.files.insert(manifest, xml);
    return result;
}

QJsonObject FamilyLayout::report() const
{
    QJsonArray catalogs;
    for (auto it = counts.cbegin(); it != counts.cend(); ++it)
        catalogs.append(QJsonObject{{"path", it.key()}, {"records", it.value()}});
    return {{"manifest", manifest}, {"catalogs", catalogs}};
}

bool FamilyLayout::writeNewFolder(const QString &destination, QString *message) const
{
    QFileInfo target(destination);
    if (!error.isEmpty() || files.isEmpty() || destination.isEmpty() || target.exists()
        || target.isSymLink() || !target.dir().exists()) {
        *message = "Choose a new folder under an existing directory.";
        return false;
    }
    QTemporaryDir stage(target.dir().filePath(".sc2-layout-XXXXXX"));
    if (!stage.isValid()) {
        *message = stage.errorString();
        return false;
    }
    for (auto it = files.cbegin(); it != files.cend(); ++it) {
        QFile file(stage.filePath(it.key()));
        if (!QDir().mkpath(QFileInfo(file).absolutePath()) || !file.open(QIODevice::NewOnly | QIODevice::WriteOnly)
            || file.write(it.value()) != it.value().size() || !file.flush()) {
            *message = "Cannot write " + it.key() + ": " + file.errorString();
            return false;
        }
    }
    if (!QDir().rename(stage.path(), target.absoluteFilePath())) {
        *message = "Cannot publish new folder: " + destination;
        return false;
    }
    stage.setAutoRemove(false);
    return true;
}
