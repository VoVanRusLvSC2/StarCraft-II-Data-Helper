#pragma once

#include "core/UnitFamilyDetector.h"
#include <QJsonObject>

struct FamilyLayout
{
    QString error;
    QMap<QString, QByteArray> files;
    QMap<QString, int> counts;

    QJsonObject report() const;
    bool writeNewFolder(const QString &destination, QString *error) const;
};

FamilyLayout planFamilyLayout(const AnalysisResult &analysis, const QVector<UnitFamily> &families);
