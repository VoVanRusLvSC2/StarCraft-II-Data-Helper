#include <QtTest/QtTest>

#include "app/TranslationManager.h"
#include "core/BackupManager.h"
#include "core/CatalogEnumRepair.h"
#include "core/FolderAnalyzer.h"
#include "core/XmlParsePolicy.h"
#include "core/MergeService.h"
#include "core/M3ModelParser.h"
#include "core/ReferenceRenamer.h"
#include "core/StandardNamePlanner.h"
#include "core/DataCollectionScalePolicy.h"
#include "core/ExternalConsumerSafetyPolicy.h"
#include "core/UnitFamilyDetector.h"
#include "core/DataCollectionAliasMapper.h"
#include "core/DataCollectionPreservation.h"
#include "core/DataCollectionUnitBuilder.h"
#include "core/DeepCleanupService.h"
#include "core/DependencyUsageReport.h"
#include "core/DecorationMapCopyService.h"
#include "core/DecorationStreamingPlanner.h"
#include "core/ArchiveCompressionService.h"
#include "core/MapPerformanceAnalyzer.h"
#include "core/MapPreviewData.h"
#include "core/MapRegionRepository.h"
#include "core/Sc2Archive.h"
#include "core/UnifiedReferenceIndex.h"
#include "core/GalaxyReferenceSpans.h"
#include "core/GalaxyDeclarationOrder.h"
#include "core/GuiTypeBindings.h"
#include "core/CatalogLinkSchema.h"
#include "core/XmlLoader.h"
#include "core/GameDataIncludeManifest.h"
#include "core/XmlCleanupUtils.h"
#include "core/ObjectsReferenceSpans.h"
#include "ui/ObjectFilterProxyModel.h"
#include "ui/ObjectTableModel.h"
#include "ui/UnusedPage.h"

#include <QDir>
#include <QCoreApplication>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QSet>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardItemModel>
#include <QTemporaryDir>
#include <QStringList>
#include <QTabWidget>
#include <QTranslator>
#include <QXmlStreamReader>
#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <optional>
#include <pugixml.hpp>

#ifdef SC2DH_USE_STORMLIB
#include <StormLib.h>
#endif

namespace {

bool writeTextFile(const QString &path, const QByteArray &content)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    if (file.write(content) != content.size()) {
        return false;
    }
    file.close();
    return true;
}

#ifdef SC2DH_USE_STORMLIB
bool createTestMpqArchive(const QString &archivePath,
                          const QHash<QString, QByteArray> &entries,
                          QString *errorMessage)
{
    QFile::remove(archivePath);
    HANDLE archive = nullptr;
    const DWORD createFlags = MPQ_CREATE_ARCHIVE_V1 | MPQ_CREATE_LISTFILE;
    if (!SFileCreateArchive(reinterpret_cast<const TCHAR *>(archivePath.utf16()),
                            createFlags,
                            DWORD(std::max(16, int(entries.size()) + 8)),
                            &archive)) {
        if (errorMessage)
            *errorMessage = QStringLiteral("SFileCreateArchive failed: %1").arg(GetLastError());
        return false;
    }

    QTemporaryDir sourceDir;
    if (!sourceDir.isValid()) {
        SFileCloseArchive(archive);
        if (errorMessage)
            *errorMessage = QStringLiteral("Unable to create temporary MPQ source directory.");
        return false;
    }

    int index = 0;
    for (auto it = entries.cbegin(); it != entries.cend(); ++it) {
        const QString sourcePath = QDir(sourceDir.path()).absoluteFilePath(QStringLiteral("entry_%1.bin").arg(index++));
        if (!writeTextFile(sourcePath, it.value())) {
            SFileCloseArchive(archive);
            if (errorMessage)
                *errorMessage = QStringLiteral("Unable to stage MPQ entry %1.").arg(it.key());
            return false;
        }
        const QByteArray archiveName = QDir::cleanPath(it.key()).replace('/', '\\').toUtf8();
        const DWORD flags = MPQ_FILE_REPLACEEXISTING | MPQ_FILE_COMPRESS | MPQ_FILE_SINGLE_UNIT;
        if (!SFileAddFileEx(archive,
                            reinterpret_cast<const TCHAR *>(sourcePath.utf16()),
                            archiveName.constData(),
                            flags,
                            MPQ_COMPRESSION_ZLIB,
                            MPQ_COMPRESSION_NEXT_SAME)) {
            SFileCloseArchive(archive);
            if (errorMessage)
                *errorMessage = QStringLiteral("SFileAddFileEx failed for %1: %2").arg(it.key()).arg(GetLastError());
            return false;
        }
    }

    if (!SFileFlushArchive(archive)) {
        SFileCloseArchive(archive);
        if (errorMessage)
            *errorMessage = QStringLiteral("SFileFlushArchive failed: %1").arg(GetLastError());
        return false;
    }
    if (!SFileCloseArchive(archive)) {
        if (errorMessage)
            *errorMessage = QStringLiteral("SFileCloseArchive failed: %1").arg(GetLastError());
        return false;
    }
    return true;
}
#endif

QString sampleRootXmlA()
{
    return QStringLiteral(
        "<Root>\n"
        "  <Entries>\n"
        "    <CUnit id=\"LocalDup\"/>\n"
        "    <CUnit id=\"LocalDup\"/>\n"
        "    <CUnit id=\"UnitA\">\n"
        "      <Name value=\"Marine\"/>\n"
        "    </CUnit>\n"
        "  </Entries>\n"
        "</Root>\n");
}

QString sampleRootXmlB()
{
    return QStringLiteral(
        "<Root>\n"
        "  <Entries>\n"
        "    <CUnit id=\"UnitB\">\n"
        "      <Name value=\"Marine\"/>\n"
        "    </CUnit>\n"
        "  </Entries>\n"
        "</Root>\n");
}

QString sampleRootXmlC()
{
    return QStringLiteral(
        "<Root>\n"
        "  <Entries>\n"
        "    <CUnit id=\"UnitA\">\n"
        "      <Name value=\"Marine\"/>\n"
        "    </CUnit>\n"
        "  </Entries>\n"
        "</Root>\n");
}

bool createSampleFolder(QTemporaryDir *tempDir, QString *rootFolder)
{
    if (!tempDir || !tempDir->isValid()) {
        return false;
    }

    const QString root = tempDir->path();
    if (!QDir(root).mkpath(QStringLiteral("GameData"))) {
        return false;
    }

    if (!writeTextFile(QDir(root).absoluteFilePath(QStringLiteral("GameData/A.xml")), sampleRootXmlA().toUtf8())) {
        return false;
    }
    if (!writeTextFile(QDir(root).absoluteFilePath(QStringLiteral("GameData/B.xml")), sampleRootXmlB().toUtf8())) {
        return false;
    }
    if (!writeTextFile(QDir(root).absoluteFilePath(QStringLiteral("GameData/C.xml")), sampleRootXmlC().toUtf8())) {
        return false;
    }
    if (!writeTextFile(QDir(root).absoluteFilePath(QStringLiteral("GameData/readme.txt")), QByteArrayLiteral("not xml"))) {
        return false;
    }

    *rootFolder = root;
    return true;
}

class DynamicUiTestTranslator final : public QTranslator
{
public:
    QString translate(const char *context, const char *sourceText,
                      const char *disambiguation = nullptr, int n = -1) const override
    {
        Q_UNUSED(disambiguation);
        Q_UNUSED(n);
        if (QByteArray(context ? context : "") != QByteArrayLiteral("DynamicUI"))
            return {};
        const QByteArray source(sourceText ? sourceText : "");
        if (source == QByteArrayLiteral("Static caption"))
            return QStringLiteral("Localized caption");
        if (source == QByteArrayLiteral("Overview"))
            return QStringLiteral("Localized overview");
        if (source == QByteArrayLiteral("Object"))
            return QStringLiteral("Localized object");
        if (source == QByteArrayLiteral("Status"))
            return QStringLiteral("Localized status");
        if (source == QByteArrayLiteral("Unused candidate"))
            return QStringLiteral("Localized unused candidate");
        // A real map object may legitimately have this same spelling. The
        // widget tree must preserve runtime/domain values rather than treat
        // them as a display enum merely because a catalog key exists.
        if (source == QByteArrayLiteral("Marine"))
            return QStringLiteral("Must not replace map data");
        return {};
    }

    bool isEmpty() const override { return false; }
};

} // namespace

#include "core/FamilyLayout.h"

class CoreTests : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void familyLayoutExport()
    {
        AnalysisResult data;
        data.rootFolder = "example.SC2Map";
        const QString prefix = "Base.SC2Data/GameData/";
        data.sourceXmlByFile["Base.SC2Data/GameData.xml"] =
            "<Includes><Catalog path='GameData/Z.xml'/><Catalog path='GameData/A.xml'/></Includes>";
        data.sourceXmlByFile[prefix + "Z.xml"] =
            "<Catalog><!--note--><CUnit id='Hero'><LifeMax value='10'/></CUnit><CUnit default='1'/></Catalog>";
        data.sourceXmlByFile[prefix + "A.xml"] =
            "<Catalog><CActorUnit id='Hero'/><CUnit id='Hero'><LifeMax value='20'/></CUnit></Catalog>";
        data.sourceXmlByFile[prefix + "Unused.xml"] = "<Catalog><CUnit id='Inactive'/></Catalog>";
        for (const auto &type : {QString("CUnit"), QString("CActorUnit"), QString("CUnit")}) {
            DataNode node;
            node.sourceFile = prefix + (data.nodes.isEmpty() ? "Z.xml" : "A.xml");
            node.parentNode = "Catalog";
            node.id = "Hero";
            node.elementName = type;
            data.nodes.append(node);
        }
        UnitFamily hero;
        hero.rootId = "Hero";
        hero.rootNodeIndex = 0;
        hero.objects = {{0}, {1}, {2}};
        const auto plan = planFamilyLayout(data, {hero});
        QVERIFY2(plan.error.isEmpty(), qPrintable(plan.error));
        QCOMPARE(plan.files.size(), 3);
        const auto xml = plan.files.value("GameData/Unit/Hero/Hero.xml");
        QVERIFY(xml.contains("<!--note-->") && xml.contains("CActorUnit"));
        QVERIFY(xml.contains("\"10\"") && xml.indexOf("\"10\"") < xml.indexOf("\"20\""));
        QVERIFY(plan.files.value("GameData/base.xml").contains("default=\"1\""));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QString error;
        const QString target = dir.filePath("Base.SC2Data");
        QVERIFY2(plan.writeNewFolder(target, &error), qPrintable(error));
        QVERIFY(!plan.writeNewFolder(target, &error));
        AnalysisResult check;
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(), {}, &check, &error), qPrintable(error));
        QCOMPARE(check.nodes.size(), 4);
        QVERIFY(check.parseErrors.isEmpty());
        data.sourceXmlByFile.remove(prefix + "A.xml");
        QVERIFY(!planFamilyLayout(data, {hero}).error.isEmpty());
    }
    void actorUnitBirthTokenCreatesUsageRoot();
    void galaxyRenameOnlyChangesTypedLiteralSpans();
    void galaxyOpaqueStringBlocksRename();
    void galaxyMergePreservesDisplayAndComments();
    void galaxyUnresolvedReferencesBlockMerge();
    void galaxyShadowedConstantRemainsUnknown();
    void guiGamelinkUsesParamDefinitionCatalog();
    void guiNativeFunctionParameterUsesShippedTypes();
    void guiNativeConflictingProjectDefinitionRemainsUnknown();
    void guiNativeBindingChangeRejectsStaleApply();
    void guiLibraryScopedParameterDefinitionsStaySeparate();
    void guiCatalogFacingSpecialTypesRemainProtected();
    void optimizationCliKeepsOtherCatalogIdentity();
    void optimizationCliReportsNoSafeCandidatesWhenDependencyMissing();
    void guiMergePreservesDisplayAndComments();
    void mergeTypedConsumersUseCatalogWhenIdsOverlap();
    void mergeXmlReferencesUseTargetCatalog();
    void mergeVerifierFindsDanglingTypedConsumersWithoutTarget();
    void mergeVerifierReadsObjectsWithoutRemovedTarget();
    void mergeAmbiguousUnscopedConsumerBlocksRemoval();
    void xmlUnknownCarriersBlockOnlyAffectedTargets();
    void caseVariantTypedReferenceRejectsMutation();
    void caseVariantGalaxyReferenceRejectsMutation();
    void removedReferenceVerifierReadsUnknownXmlWithoutTarget();
    void xmlTypedCarrierRewritesWithUnknownNeighbor();
    void xmlKnownAssetPathDoesNotFollowCatalogRename();
    void guiUnresolvedTypeBlocksRename();
    void guiUnresolvedTypeBlocksMerge();
    void guiRenameOnlyChangesEstablishedGamelinkValues();
    void declaredDependencyIsNotAssumedLoaded();
    void declaredDependenciesRetainOrderAndFallback();
    void explicitDependencyRootsTraceTransitiveCycleAndHashSources();
    void explicitHandleMappingsLocateTransitiveDependencies();
    void folderDependencyLayersAreReadAndPinnedWithoutAssumingPrecedence();
    void ambiguousArchiveEntryDoesNotPickCaseVariant();
    void explicitDependencyRootsRejectAmbiguityAndTraversal();
    void dependencyLayerWithoutComponentListIsNotActivated();
    void layeredDeclarationsPreserveCollisionsAndInvalidateLocalValues();
    void missingLocalActorTargetIsNotDeletionProof();
    void catalogRemovalChecksIncomingDeclarationIdentity();
    void catalogIdentityRemovalRetainsOtherCatalog();
    void requirementNodeCatalogIsDistinct();
    void mutableGalaxyVariableDoesNotProveUnused();
    void oversizedGalaxySourceBlocksFalseSafe();

    void schemaCacheDetectsIncompatibleIndex();
    void tokenContextProtectsResolvedTargets();
    void galaxyConcatenationProtectsTarget();
    void arrayEqualityIsNotRemovalProof();
    void arrayDeclarationsKeepOrdinalsMarkersAndProvenance();
    void ambiguousParentDoesNotClaimInheritedScalarKnown();
    void catalogIdentityKeepsIndependentIds();
    void catalogDefaultsAndNestedIdsAreSeparate();
    void localClassDefaultAddsTypedReferenceInObjectContext();
    void ambiguousClassDefaultsStayUnknownInAffectedCatalog();
    void componentListExcludesUnlistedGameDataFromSafePlans();
    void folderGameDataManifestSelectsActiveCatalogs();
    void localScalarValuesPreserveExplicitPresenceAndProvenance();
    void rootScalarAttributeCleanupRequiresResolvedProvenance();
    void unsupportedScalarDuplicateAndRemovedStayUnknown();

    void xmlTokenNoOpAndMutationPreserveData();
    void xmlTokenDeclarationsAffectEquivalence();
    void actorEventChildCarriersAreNotBroken();

    void folderScanAndAnalysis();
    void analysisCompletenessIsCompleteWhenAllSourcesParse();
    void parseErrorBlocksFalseSafeUnused();
    void incompleteAnalysisRejectsDestructiveApply();
    void changedSourceRejectsStaleDestructiveApply();
    void xmlParseAndLookup();
    void duplicateIdDetection();
    void duplicateContentDetection();
    void duplicateBodyRequiresSameTypeAndExactNestedBody();
    void backupCreation();
    void folderTransactionRollsBackOnValidationFailure();
    void folderTransactionRejectsStaleSettingsBeforeBackup();
    void folderTransactionSerializesSameRootWriters();
    void folderTransactionPreservesConcurrentExternalChanges();
    void folderTransactionRejectsStaleSourceBeforeCommit();
    void localizationWidgetTreeRetranslatesAndPreservesDomainValue();
    void dryRunGeneration();
    void unusedPageRequiresCurrentPreview();
    void selectedNodeRemoval();
    void removeMultipleSameNameSiblingsWithoutIndexShift();
    void saveFailureSafety();
    void archiveAnalysis();
    void archiveRewriteRoundTrip();
    void archiveDataCollectionCreatesFileAndListfile();
    void archiveSaveCopyRemovesEntriesAndUpdatesListfile();
    void objectFileFilterUsesFullSourcePath();
    void normalizedDuplicateIgnoresOnlyRootIdentity();
    void tokenAwareReplacementVariants();
    void numericOnlyIdsAreNotRewritten();
    void unifiedReferenceIndexClassifiesStrongWeakAssetAndBinaryReferences();
    void objectsIndexUsesScopedSpansAndIgnoresComments();
    void mergePreviewAndApplyRedirectBeforeDelete();
    void mergeAllowsManualUnrelatedExactDuplicateAndActorEvents();
    void mergeRewritesNonXmlReferenceFiles();
    void mergeRewritesScopedObjectsCarrier();
    void mergeBlocksBinaryNonRewritableReferences();
    void mergeDoesNotRewriteSurvivingCatalogIdentityIds();
    void mergeAllowsResidualOldIdWarning();
    void mergeRollbackOnFailure();
    void unusedSafetyClassification();
    void unusedReachabilityDistinguishesStatesAndPaths();
    void unusedReachabilityUsesActorUnitNameWithoutTestRefs();
    void unusedObjectChainsCoverFullCatalogGraphAndPlacementRoots();
    void unusedDeletionRemovesWholeUnusedChain();
    void unusedDeletionSkipsPartialChainWithoutFailingBatch();
    void unusedDeletionPreservesDataCollectionLinks();
    void editorRuntimeCatalogObjectsAreProtected();
    void deepCleanupAppliesSafeCandidates();
    void deepCleanupRemovesStructurallyInvalidActorEvents();
    void deepCleanupPlanningFailureLeavesOriginalsByteIdentical();
    void binaryAssetReferencesProtectImports();
    void standaloneModExternalConsumersAreProtected();
    void largeDataCollectionPlansRequireExplicitReview();
    void deepCleanupRemovesRedundantInheritedXmlNodes();
    void deepCleanupReportsAssetAndTriggerOptimization();
    void deepCleanupReportsSemanticDuplicateReview();
    void dependencyUsageReportExportsRealUsagePaths();
    void mapPerformanceAnalyzerBuildsEstimatedStaticRiskHeatmap();
    void readsRealSc2RegionXmlAndPreservesGeometry();
    void realMapRegionReader();
    void malformedOrUnsupportedRegionIsFailClosed();
    void mapPreviewParsesTerrainAndRejectsMalformedHeightData();
    void maximumCompressionFailurePathsPreserveSourceAndOutput();
    void decorationXmlRoundTripAndRegionScopeIsolation();
    void decorationStreamingParsesZonesAndGeneratesGalaxy();
    void decorationStreamingPreservesActorOrientation();
    void decorationStreamingRestoresExecutableGalaxy();
    void decorationStreamingPreservesExactAngleLiterals();
    void decorationStreamingInitializesPlacementBeforeDoodad();
    void decorationMapCopyPreloadsNativeVariants();
    void decorationModelsPreventVariantFallbackAndRestoreExactly();
    void decorationRuntimeInitializationKeepsDeclarationsFirst();
    void decorationAiBuildingsFollowControllersAndStructureInheritance();
    void decorationHiddenAiProtectionRequiresBothFlags();
    void decorationStreamingRegionEntryRestoresVisibility();
    void decorationStreamingPreservesNullableTintAndTerrainObjects();
    void decorationStreamingRecreatesExplicitNullableTintTypeSafely();
    void decorationMapCopyKeepsSurfacesAndTypeReferencedDoodads();
    void decorationMapCopyKeepsTriggerReferencedUnitTypes();
    void decorationGuiActionBuildsEditableSwitchAndIncludes();
    void decorationGuiActionMapCopyAndRestore();
    void decorationStreamingExtendedUnitsAndWholeMapFallback();
    void decorationExtendedUnitRuntimeMatchesPublicApi();
    void decorationStreamingKeepsExternallyReferencedDoodadsStatic();
    void decorationStreamingSupportsManualAssignmentOverrides();
    void decorationStreamingSupportsSparseZoneIds();
    void decorationStreamingRejectsInvalidGalaxyOptions();
    void decorationStreamingBuildsOptimizedObjectsArtifacts();
    void decorationStreamingMovesOnlySimpleUnreferencedUnits();
    void decorationStreamingUsesRegionNamesAndPreservesForcedPlacement();
    void decorationStreamingKeepsLargeRegionFunctionsWithinCompilerRange();
    void decorationStreamingKeepsUnrecreatedDoodadPropertiesInObjects();
    void decorationStreamingRejectsLossyPlacementData();
    void decorationStreamingReadsCompleteNumericValues();
    void decorationStreamingInjectsGalaxyIncludeOnce();
    void decorationStreamingPreparesArchivePatch();
    void decorationVisibilityStreamingPreservesObjectsAndGeneratesRestoreApi();
    void decorationMapCopyServiceCreatesOptimizedArchive();
    void decorationMapCopyRestoresUnitsWithoutCatalogChanges();
    void decorationCliCreatesOptimizedArchiveAndReport();
    void unitFamilyDetectionAndStandardPlanning();
    void renamePlannerStandardizesOwnedCustomCatalogTypes();
    void renamePlannerBlocksConflicts();
    void renamePlannerSkipsDependencyCatalogObjects();
    void renamePlannerSkipsActorUnitsOutsideFamilyScope();
    void catalogEnumRepairFixesLegacyRenameDamage();
    void reservedCatalogFilterTokensAreNotReferences();
    void referenceRenamePreviewAndApply();
    void referenceRenameRewritesSafeTextReferences();
    void objectsUnclassifiedTokenBlocksRename();
    void referenceRenameRewritesDeclaredAlertLink();
    void referenceRenameBlocksBinaryReferences();
    void referenceRenameDistinguishesSkippedStepFromFailure();
    void referenceRenameDoesNotRewriteFilterFields();
    void referenceRenameDoesNotRewriteUntypedEnumValues();
    void referenceRenameDoesNotRewriteParentFields();
    void referenceRenameUsesTypedCatalogFields();
    void referenceRenameActorIdDoesNotRewriteUnitScope();
    void referenceRenameSkipsOccupiedTargetWhenOwnerNotMoved();
    void referenceRenameRollback();
    void dataCollectionAliasMapping();
    void dataCollectionCreatePreviewAndApply();
    void dataCollectionOffersSingleCustomUnit();
    void dataCollectionUsesRootRaceAndFamilyCategories();
    void dataCollectionFallbackDetectsCustomFamiliesWithoutAtSign();
    void dataCollectionUnitAbilWeaponModeSplitsRoots();
    void dataCollectionTypedPreservesLegacyNonScopedAbilityRecords();
    void dataCollectionTypedSplitPreservesEveryCatalogRecord();
    void dataCollectionPreservationRestoresLossyXml();
    void dataCollectionMigrationPreservesExistingTargetRecords();
    void dataCollectionTypedSplitAssignsCanonicalSharedOwnership();
    void dataCollectionMigrationRollbackRestoresAllCollections();
    void dataCollectionPatternInheritanceValidation();
    void dataCollectionRecognizesEvoSemanticPatternNames();
    void dataCollectionEntityRootsAndConflicts();
    void gargantuaReferenceFixture();
    void gargantuaApplyFixture();
    void zombieWorldUpdate3Audit();
    void dataCollectionUpdatePreservesAndSorts();
    void dataCollectionRollback();
    void autoCollectionSurvivesOptimizationBatch();
    void folderAnalysisStoresFullXmlSource();
    void folderAnalysisCanBeCancelled();
    void unrelatedIdenticalBodiesAreAllowed();
    void m3ParserReadsRealModelFixture();
    void folderTransactionRollsBackIfSettingsChangeMidCommit();
};

void CoreTests::m3ParserReadsRealModelFixture()
{
    const QStringList paths = {
        QStringLiteral("C:/Users/Vladimir/Downloads/SMX3_Marine.m3"),
        QStringLiteral("C:/Users/Vladimir/Downloads/BattleStation_ConstructionRobot.m3")
    };
    if (!QFileInfo::exists(paths.front()))
        QSKIP("Real M3 fixture is unavailable.");

    for (const QString &path : paths)
    {
        if (!QFileInfo::exists(path))
            continue;
        QFile file(path);
        QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(path));
        M3Model model;
        QString error;
        QVERIFY2(M3ModelParser().parseStaticModel(file.readAll(), &model, &error), qPrintable(path + QStringLiteral(": ") + error));
        QVERIFY2(!model.vertices.isEmpty(), qPrintable(path));
        QVERIFY2(!model.triangles.isEmpty(), qPrintable(path));
        QVERIFY2(model.boneCount > 0, qPrintable(path));
        QCOMPARE(model.bones.size(), model.boneCount);
        QVERIFY2(std::any_of(model.bones.cbegin(), model.bones.cend(), [](const M3Bone &bone) {
            return !bone.name.isEmpty();
        }), qPrintable(path));
        QVERIFY2(!model.sequences.isEmpty(), qPrintable(path));
        QVERIFY2(!model.materials.isEmpty(), qPrintable(path));
        QVERIFY2(std::any_of(model.materials.cbegin(), model.materials.cend(), [](const M3Material &material) {
            return !material.diffuseTexturePath.isEmpty();
        }), qPrintable(path));
        QVERIFY2(std::any_of(model.triangles.cbegin(), model.triangles.cend(), [](const M3Triangle &triangle) {
            return triangle.materialIndex >= 0;
        }), qPrintable(path));
        QVERIFY2(!model.diagnostics.isEmpty(), qPrintable(path));
    }
}


void CoreTests::xmlTokenNoOpAndMutationPreserveData()
{
    const QByteArray source = QByteArrayLiteral("<?xml version=\"1.0\"?><Catalog xmlns:ext=\"urn:audit\"><!--keep--><CEffectSet id=\"Template\"><?token id=\"suffix\" value=\"Target\"?><ext:Unknown ext:flag=\"yes\"> meaningful text </ext:Unknown><EffectArray value=\"Audit##suffix##\"/></CEffectSet><CEffectDamage id=\"Discard\"/></Catalog>");
    XmlLoader loader;
    QString error;
    QVector<DataNode> nodes;
    QVERIFY2(loader.extractNodes(QStringLiteral("EffectData.xml"), source, &nodes, &error), qPrintable(error));
    QCOMPARE(nodes.size(), 2);
    QVERIFY(nodes.first().serializedXml.contains(QStringLiteral("<?token")));
    QByteArray rewritten;
    QVERIFY2(loader.removeNodesByLocation(source, {}, &rewritten, &error), qPrintable(error));
    QCOMPARE(rewritten, source);
    QVERIFY2(loader.removeNodesByLocation(source, {nodes.last().originalLocation}, &rewritten, &error), qPrintable(error));
    QVERIFY(rewritten.contains("<?token id=\"suffix\" value=\"Target\"?>"));
    QVERIFY(rewritten.contains("<!--keep-->"));
    QVERIFY(rewritten.contains("xmlns:ext=\"urn:audit\""));
    QVERIFY(rewritten.contains(" meaningful text "));
    QVERIFY(rewritten.contains("ext:flag=\"yes\""));
    QVERIFY(!rewritten.contains("Discard"));
}

void CoreTests::xmlTokenDeclarationsAffectEquivalence()
{
    XmlLoader loader;
    QString error;
    QVector<DataNode> nodes;
    QVERIFY(loader.extractNodes(QStringLiteral("EffectData.xml"), QByteArrayLiteral("<Catalog><CEffectSet id=\"A\"><?token id=\"suffix\" value=\"One\"?><EffectArray value=\"##suffix##\"/></CEffectSet><CEffectSet id=\"B\"><?token id=\"suffix\" value=\"Two\"?><EffectArray value=\"##suffix##\"/></CEffectSet></Catalog>"), &nodes, &error));
    QCOMPARE(nodes.size(), 2);
    QVERIFY(nodes[0].contentHash != nodes[1].contentHash);
    pugi::xml_document a, b;
    pugi::xml_node ar, br;
    QVERIFY(sc2dh::xmlcleanup::loadSerializedRoot(nodes[0].serializedXml, &a, &ar));
    QVERIFY(sc2dh::xmlcleanup::loadSerializedRoot(nodes[1].serializedXml, &b, &br));
    QVERIFY(sc2dh::xmlcleanup::canonicalNode(ar, true, true) != sc2dh::xmlcleanup::canonicalNode(br, true, true));
}

void CoreTests::actorEventChildCarriersAreNotBroken()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("ActorData.xml")), QByteArrayLiteral("<Catalog><CActorUnit id=\"Audit\"><On><Terms value=\"UnitBirth.Audit\"/><Send value=\"Create\"/></On></CActorUnit></Catalog>")));
    AnalysisResult analysis;
    QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    for (const auto &candidate : analysis.deepCleanupCandidates)
        QVERIFY2(candidate.kind != DeepCleanupKind::BrokenActorEvent || candidate.state != CandidateState::Safe, qPrintable(candidate.reason));
}


void CoreTests::tokenContextProtectsResolvedTargets()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("EffectData.xml")), QByteArrayLiteral("<Catalog><CEffectDamage id=\"AuditOne\"/><CEffectDamage id=\"AuditTwo\"/><CEffectSet id=\"Template\" default=\"1\"><?token id=\"suffix\" value=\"One\"?><EffectArray value=\"Audit##suffix##\"/></CEffectSet><CEffectSet id=\"Child\" parent=\"Template\"><?token id=\"suffix\" value=\"Two\"?></CEffectSet></Catalog>")));
    AnalysisResult analysis; QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(), {QStringLiteral("Child")}, &analysis, &error), qPrintable(error));
    int protectedTargets = 0;
    for (const auto &candidate : analysis.unusedCandidates)
        if (analysis.nodes[candidate.nodeIndex].id.startsWith(QStringLiteral("Audit"))) {
            QVERIFY(candidate.state != CandidateState::Safe);
            ++protectedTargets;
        }
    QCOMPARE(protectedTargets, 2);
}
void CoreTests::galaxyConcatenationProtectsTarget()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("UnitData.xml")), QByteArrayLiteral("<Catalog><CUnit id=\"AuditSpawn\"/><CEffectDamage id=\"Independent\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("MapScript.galaxy")), QByteArrayLiteral("void Audit() { UnitCreate(1, \"Audit\" + \"Spawn\", 0, 1, Point(0,0), 0); }")));
    AnalysisResult analysis; QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    for (const auto &candidate : analysis.unusedCandidates) {
        const QString id=analysis.nodes[candidate.nodeIndex].id;
        if (id == QStringLiteral("AuditSpawn")) QVERIFY(candidate.state != CandidateState::Safe);
        if (id == QStringLiteral("Independent")) QCOMPARE(candidate.state, CandidateState::Safe);
    }
}
void CoreTests::arrayDeclarationsKeepOrdinalsMarkersAndProvenance()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString source=QDir(dir.path()).filePath(QStringLiteral("EffectData.xml"));
    QVERIFY(writeTextFile(source,QByteArrayLiteral(
        "<Catalog><CEffectSet default=\"1\"><EffectArray value=\"Default\"/></CEffectSet>"
        "<CEffectSet id=\"Parent\"><EffectArray value=\"First\"/><EffectArray index=\"3\" value=\"Second\"/></CEffectSet>"
        "<CEffectSet id=\"Child\" parent=\"Parent\"><EffectArray index=\"Named\" removed=\"1\"/>"
        "<EffectArray value=\"\"/></CEffectSet>"
        "<CUnit id=\"Nested\"><Fidget><ChanceArray index=\"1\" value=\"0.5\"/>"
        "<ChanceArray index=\"2\" removed=\"1\"/></Fidget></CUnit></Catalog>")));
    AnalysisResult analysis;
    QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    const DataNode *child=nullptr,*nested=nullptr,*parent=nullptr,*classDefault=nullptr;
    for(const auto &node:analysis.nodes)
        if(node.id==QStringLiteral("Child")) child=&node;
        else if(node.id==QStringLiteral("Nested")) nested=&node;
        else if(node.id==QStringLiteral("Parent")) parent=&node;
        else if(node.id.isEmpty() && node.elementName==QStringLiteral("CEffectSet")) classDefault=&node;
    QVERIFY(child);QVERIFY(parent);QVERIFY(classDefault);
    QCOMPARE(classDefault->arrayDeclarations.size(),1);
    QCOMPARE(parent->arrayDeclarations.size(),2);
    QCOMPARE(child->arrayDeclarations.size(),2);
    QCOMPARE(child->arraySourceChain.size(),3);
    QCOMPARE(analysis.nodes[child->arraySourceChain[0]].id,QString());
    QCOMPARE(analysis.nodes[child->arraySourceChain[1]].id,QStringLiteral("Parent"));
    QCOMPARE(analysis.nodes[child->arraySourceChain[2]].id,QStringLiteral("Child"));
    QCOMPARE(classDefault->arrayDeclarations[0].rawValue,QStringLiteral("Default"));
    QCOMPARE(parent->arrayDeclarations[0].fieldOrdinal,1);
    QCOMPARE(parent->arrayDeclarations[0].rawValue,QStringLiteral("First"));
    QCOMPARE(parent->arrayDeclarations[1].fieldOrdinal,2);
    QVERIFY(parent->arrayDeclarations[1].hasIndex);
    QCOMPARE(parent->arrayDeclarations[1].rawIndex,QStringLiteral("3"));
    QCOMPARE(parent->arrayDeclarations[1].rawValue,QStringLiteral("Second"));
    QVERIFY(parent->arrayDeclarations[1].address.path.endsWith(QStringLiteral("/EffectArray[2]")));
    QCOMPARE(child->arrayDeclarations[0].declaration.object.id,QStringLiteral("Child"));
    QVERIFY(child->arrayDeclarations[0].hasRemoved);
    QCOMPARE(child->arrayDeclarations[0].rawRemoved,QStringLiteral("1"));
    QVERIFY(!child->arrayDeclarations[0].hasValue);
    QVERIFY(child->arrayDeclarations[1].hasValue);
    QCOMPARE(child->arrayDeclarations[1].rawValue,QString());
    QVERIFY(!child->arrayDeclarations[1].hasRemoved);
    for(const DataNode *owner:{classDefault,parent,child})
        for(const auto &item:owner->arrayDeclarations) QCOMPARE(item.declaration.source,source);
    QVERIFY(nested);
    QCOMPARE(nested->arrayDeclarations.size(),2);
    QCOMPARE(nested->arrayDeclarations[0].field,QStringLiteral("ChanceArray"));
    QCOMPARE(nested->arrayDeclarations[0].fieldOrdinal,1);
    QVERIFY(nested->arrayDeclarations[0].address.path.endsWith(QStringLiteral("/Fidget[1]/ChanceArray[1]")));
    QCOMPARE(nested->arrayDeclarations[1].fieldOrdinal,2);
    QVERIFY(nested->arrayDeclarations[1].hasRemoved);
    for(const auto &candidate:analysis.deepCleanupCandidates)
        if(candidate.label==QStringLiteral("Child.EffectArray"))
            QVERIFY(candidate.state!=CandidateState::Safe);
}

void CoreTests::ambiguousParentDoesNotClaimInheritedScalarKnown()
{
    QTemporaryDir dir; QVERIFY(dir.isValid());
    const QByteArray xml=QByteArrayLiteral("<Catalog>"
        "<CUnit default=\"1\"><LifeMax value=\"100\"/></CUnit>"
        "<CUnit id=\"Parent\"><LifeMax value=\"200\"/></CUnit>"
        "<CUnit id=\"Parent\"><LifeMax value=\"300\"/></CUnit>"
        "<CUnit id=\"Inherited\" parent=\"Parent\"/>"
        "<CUnit id=\"Explicit\" parent=\"Parent\"><LifeMax value=\"400\"/></CUnit>"
        "</Catalog>");
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("UnitData.xml")),xml));
    AnalysisResult analysis; QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    const DataNode *inherited=nullptr,*explicitNode=nullptr;
    for(const auto &node:analysis.nodes) {
        if(node.id==QStringLiteral("Inherited")) inherited=&node;
        if(node.id==QStringLiteral("Explicit")) explicitNode=&node;
    }
    QVERIFY(inherited); QVERIFY(explicitNode);
    QVERIFY(inherited->resolutionIssues.join(QLatin1Char('\n')).contains(QStringLiteral("2 local declarations")));
    const auto inheritedValue=std::find_if(inherited->resolvedValues.cbegin(),inherited->resolvedValues.cend(),
        [](const auto &value) { return value.raw==QStringLiteral("100"); });
    QVERIFY(inheritedValue!=inherited->resolvedValues.cend());
    QVERIFY(!inheritedValue->known);
    QVERIFY(inheritedValue->rule.contains(QStringLiteral("parent chain unresolved")));
    const auto explicitValue=std::find_if(explicitNode->resolvedValues.cbegin(),explicitNode->resolvedValues.cend(),
        [](const auto &value) { return value.raw==QStringLiteral("400"); });
    QVERIFY(explicitValue!=explicitNode->resolvedValues.cend());
    QVERIFY(explicitValue->known);

    QByteArray deep("<Catalog><CUnit id=\"Depth0\"><LifeMax value=\"1\"/></CUnit>");
    for(int index=1;index<=33;++index)
        deep += "<CUnit id=\"Depth"+QByteArray::number(index)+"\" parent=\"Depth"
            +QByteArray::number(index-1)+"\"/>";
    deep += "</Catalog>";
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("UnitData.xml")),deep));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    const auto longChain=std::find_if(analysis.nodes.cbegin(),analysis.nodes.cend(),
        [](const auto &node) { return node.id==QStringLiteral("Depth33"); });
    QVERIFY(longChain!=analysis.nodes.cend());
    QVERIFY(longChain->resolutionIssues.join(QLatin1Char('\n')).contains(QStringLiteral("32-declaration")));
}

void CoreTests::arrayEqualityIsNotRemovalProof()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("EffectData.xml")), QByteArrayLiteral("<Catalog><CEffectDamage id=\"Damage\"/><CEffectSet id=\"Parent\"><EffectArray value=\"Damage\"/></CEffectSet><CEffectSet id=\"Child\" parent=\"Parent\"><EffectArray value=\"Damage\"/></CEffectSet></Catalog>")));
    AnalysisResult analysis; QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(), {QStringLiteral("Child")}, &analysis, &error), qPrintable(error));
    for (const auto &candidate : analysis.deepCleanupCandidates)
        if (candidate.kind == DeepCleanupKind::RedundantDefaultNode && candidate.label == QStringLiteral("Child.EffectArray"))
            QVERIFY(candidate.state != CandidateState::Safe);
}
void CoreTests::catalogIdentityKeepsIndependentIds()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Data.xml")), QByteArrayLiteral("<Catalog><CEffectDamage id=\"Shared\"/><CActorModel id=\"Shared\"/><CEffectSet id=\"Root\"><EffectArray value=\"Shared\"/></CEffectSet></Catalog>")));
    AnalysisResult analysis; QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    QVERIFY(analysis.duplicateIdGroups.isEmpty());
    for (const auto &candidate : analysis.unusedCandidates) {
        const DataNode &node=analysis.nodes[candidate.nodeIndex];
        if (node.elementName == QStringLiteral("CEffectDamage")) QVERIFY(candidate.state != CandidateState::Safe);
        if (node.elementName == QStringLiteral("CActorModel")) QCOMPARE(candidate.state, CandidateState::Safe);
    }
}
void CoreTests::catalogDefaultsAndNestedIdsAreSeparate()
{
    XmlLoader loader; QVector<DataNode> nodes; QString error;
    QVERIFY(loader.extractNodes(QStringLiteral("UnitData.xml"), QByteArrayLiteral("<Catalog><CUnit default=\"1\"><LifeMax value=\"10\"/></CUnit><CUnit id=\"A\"><Extension id=\"Nested\"/></CUnit></Catalog>"), &nodes, &error));
    QCOMPARE(nodes.size(), 2);
    QCOMPARE(nodes[0].id, QString());
    QCOMPARE(nodes[0].attributes.value(QStringLiteral("default")), QStringLiteral("1"));
    QCOMPARE(nodes[1].id, QStringLiteral("A"));
}


void CoreTests::localClassDefaultAddsTypedReferenceInObjectContext()
{
    QTemporaryDir dir;QString error;AnalysisResult analysis;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Data.xml")),
        QByteArrayLiteral("<Catalog><CUnit default=\"1\"><WeaponArray Link=\"DefaultWeapon\"/></CUnit><CUnit id=\"Consumer\"/><CWeaponLegacy id=\"DefaultWeapon\"/><CWeaponLegacy id=\"IndependentWeapon\"/></Catalog>")));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    bool inherited=false,provenance=false;int weapon=-1;
    for(int i=0;i<analysis.nodes.size();++i)
        if(analysis.nodes[i].id==QStringLiteral("DefaultWeapon")) weapon=i;
    for(const auto &node:analysis.nodes)
        if(node.id==QStringLiteral("Consumer")) {
            for(const auto &edge:node.referenceEdges)
                inherited |= edge.target.catalog==QStringLiteral("cweapon")
                    && edge.target.id==QStringLiteral("DefaultWeapon");
            for(const auto &value:node.resolvedValues)
                provenance |= value.raw==QStringLiteral("DefaultWeapon")
                    && value.presence==sc2dh::ValuePresence::Present
                    && value.declaration.object.id.isEmpty()
                    && value.field.path.endsWith(QStringLiteral("/WeaponArray[1]"))
                    && value.field.carrier==QStringLiteral("Link");
        }
    QVERIFY(inherited);QVERIFY(provenance);QVERIFY(weapon>=0);
    RenamePlan plan;plan.valid=true;RenamePlanItem item;item.nodeIndex=weapon;
    item.oldId=QStringLiteral("DefaultWeapon");item.newId=QStringLiteral("RenamedWeapon");
    item.selected=true;plan.items<<item;
    const auto renamed=ReferenceRenamer().apply(analysis,plan,dir.path(),{});
    QVERIFY2(renamed.success,qPrintable(renamed.error));
    QFile xml(QDir(dir.path()).filePath(QStringLiteral("Data.xml")));
    QVERIFY(xml.open(QIODevice::ReadOnly));
    const auto output=xml.readAll();
    QVERIFY(output.contains("WeaponArray Link=\"RenamedWeapon\""));
    QVERIFY(!output.contains("WeaponArray Link=\"DefaultWeapon\""));
}

void CoreTests::ambiguousClassDefaultsStayUnknownInAffectedCatalog()
{
    QTemporaryDir dir;QString error;AnalysisResult analysis;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Data.xml")),
        QByteArrayLiteral("<Catalog><CUnit default=\"1\"><WeaponArray Link=\"FirstWeapon\"/></CUnit><CUnit default=\"1\"><WeaponArray Link=\"SecondWeapon\"/></CUnit><CUnit id=\"Consumer\"/><CEffectDamage id=\"IndependentEffect\"/></Catalog>")));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    bool affected=false,arbitraryBinding=false;
    for(const auto &node:analysis.nodes)
        if(node.id==QStringLiteral("Consumer")) {
            affected=node.resolutionIssues.join(QString()).contains(QStringLiteral("2 local default declarations"));
            for(const auto &edge:node.referenceEdges)
                arbitraryBinding |= edge.target.id==QStringLiteral("FirstWeapon")
                    || edge.target.id==QStringLiteral("SecondWeapon");
        }
    QVERIFY(affected);QVERIFY(!arbitraryBinding);
}

void CoreTests::componentListExcludesUnlistedGameDataFromSafePlans()
{
    for(const bool active : {false,true}) {
        QTemporaryDir dir;QVERIFY(dir.isValid());
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("GameData")));
        const QString catalog=QDir(dir.path()).filePath(QStringLiteral("GameData/EffectData.xml"));
        QVERIFY(writeTextFile(catalog,QByteArrayLiteral("<Catalog><CEffectDamage id=\"UnusedEffect\"/></Catalog>")));
        const QString components=QDir(dir.path()).filePath(QStringLiteral("ComponentList.SC2Components"));
        const QByteArray listed=active
            ? QByteArrayLiteral("<Components><DataComponent Type=\"gada\">GameData</DataComponent></Components>")
            : QByteArrayLiteral("<Components><DataComponent Type=\"info\">DocumentInfo</DataComponent></Components>");
        QVERIFY(writeTextFile(components,listed));
        AnalysisResult analysis;QString error;
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
        QCOMPARE(analysis.completeness,active ? AnalysisCompleteness::Complete : AnalysisCompleteness::Partial);
        bool safe=false;
        for(const auto &candidate:analysis.unusedCandidates)
            if(analysis.nodes[candidate.nodeIndex].id==QStringLiteral("UnusedEffect"))
                safe=candidate.state==CandidateState::Safe;
        QCOMPARE(safe,active);
    }
    QTemporaryDir nested;QVERIFY(nested.isValid());
    QVERIFY(QDir(nested.path()).mkpath(QStringLiteral("GameData")));
    QVERIFY(QDir(nested.path()).mkpath(QStringLiteral("Mods/Hidden.SC2Mod/Base.SC2Data/GameData")));
    QVERIFY(writeTextFile(QDir(nested.path()).filePath(QStringLiteral("GameData/EffectData.xml")),
        QByteArrayLiteral("<Catalog><CEffectDamage id=\"LocalEffect\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(nested.path()).filePath(QStringLiteral("Mods/Hidden.SC2Mod/Base.SC2Data/GameData/EffectData.xml")),
        QByteArrayLiteral("<Catalog><CEffectDamage id=\"HiddenEffect\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(nested.path()).filePath(QStringLiteral("ComponentList.SC2Components")),
        QByteArrayLiteral("<Components><DataComponent Type=\"gada\">GameData</DataComponent></Components>")));
    AnalysisResult analysis;QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(nested.path(),{},&analysis,&error),qPrintable(error));
    QCOMPARE(analysis.completeness,AnalysisCompleteness::Partial);
    for(const auto &candidate:analysis.unusedCandidates)
        QVERIFY(candidate.state!=CandidateState::Safe);
}

void CoreTests::folderGameDataManifestSelectsActiveCatalogs()
{
    QTemporaryDir dir; QVERIFY(dir.isValid());
    const QString root=dir.path();
    QVERIFY(QDir(root).mkpath(QStringLiteral("Base.SC2Data/GameData")));
    QVERIFY(writeTextFile(QDir(root).filePath(QStringLiteral("ComponentList.SC2Components")),
        QByteArrayLiteral("<Components><DataComponent Type=\"gada\">GameData</DataComponent></Components>")));
    QVERIFY(writeTextFile(QDir(root).filePath(QStringLiteral("Base.SC2Data/GameData.xml")),
        QByteArrayLiteral("<Includes><Catalog path=\"GameData/Active.xml\"/></Includes>")));
    QVERIFY(writeTextFile(QDir(root).filePath(QStringLiteral("Base.SC2Data/GameData/Active.xml")),
        QByteArrayLiteral("<Catalog><CUnit id=\"ActiveUnit\"/></Catalog>")));
    const QString inactive=QDir(root).filePath(QStringLiteral("Base.SC2Data/GameData/Inactive.xml"));
    QVERIFY(writeTextFile(inactive,
        QByteArrayLiteral("<Catalog><CUnit id=\"InactiveUnit\"/></Catalog>")));
    AnalysisResult analysis; QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(root,{},&analysis,&error),qPrintable(error));
    bool activeFound=false,inactiveFound=false;
    for(const auto &node:analysis.nodes) {
        activeFound |= node.id==QStringLiteral("ActiveUnit");
        inactiveFound |= node.id==QStringLiteral("InactiveUnit");
    }
    QVERIFY(activeFound);
    QVERIFY(!inactiveFound);
    QCOMPARE(analysis.inactiveGameDataSources,QStringList{inactive});
    QVERIFY(analysis.sourceXmlByFile.contains(inactive)); // Raw source remains auditable.

    QVERIFY(writeTextFile(QDir(root).filePath(QStringLiteral("Base.SC2Data/GameData.xml")),
        QByteArrayLiteral("<Includes><Catalog path=\"GameData/Active.xml\"/>"
                          "<Catalog path=\"../Outside.xml\"/></Includes>")));
    AnalysisResult invalid;
    QVERIFY2(FolderAnalyzer().analyzeFolder(root,{},&invalid,&error),qPrintable(error));
    QCOMPARE(invalid.completeness,AnalysisCompleteness::Partial);
    QVERIFY(invalid.incompleteSources.join(QStringLiteral("; ")).contains(QStringLiteral("Unsupported GameData include path")));
    for(const auto &candidate:invalid.unusedCandidates)
        QVERIFY(candidate.state!=CandidateState::Safe);
}

void CoreTests::localScalarValuesPreserveExplicitPresenceAndProvenance()
{
    QTemporaryDir dir;QString error;AnalysisResult analysis;
    const QString path=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    QVERIFY(writeTextFile(path,QByteArrayLiteral(
        "<Catalog><CUnit default=\"1\"><LifeMax value=\"9\"/></CUnit>"
        "<CUnit id=\"Parent\"><LifeMax value=\"0\"/></CUnit>"
        "<CUnit id=\"Child\" parent=\"Parent\"/>"
        "<CUnit id=\"DefaultConsumer\"/>"
        "<CButton id=\"Button\"><Name value=\"\"/><TintRacially value=\"false\"/></CButton>"
        "<CButton id=\"AbsentButton\"/></Catalog>")));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    const auto values=[&](const QString &id) {
        for(const auto &node:analysis.nodes) if(node.id==id) return node.resolvedValues;
        return QVector<sc2dh::ResolvedValue>{};
    };
    bool parentZero=false,childZero=false,defaultNine=false,emptyName=false,falseFlag=false;
    for(const auto &value:values(QStringLiteral("Parent")))
        parentZero |= value.known && value.raw==QStringLiteral("0")
            && value.presence==sc2dh::ValuePresence::Present
            && value.declaration.object.id==QStringLiteral("Parent")
            && value.field.path.endsWith(QStringLiteral("/LifeMax[1]"))
            && value.field.carrier==QStringLiteral("value");
    for(const auto &value:values(QStringLiteral("Child")))
        childZero |= value.known && value.effective==QStringLiteral("0")
            && value.declaration.object.id==QStringLiteral("Parent")
            && value.declaration.source==path;
    for(const auto &value:values(QStringLiteral("DefaultConsumer")))
        defaultNine |= value.known && value.effective==QStringLiteral("9")
            && value.declaration.object.id.isEmpty()
            && value.declaration.location.startsWith(QStringLiteral("/Catalog[1]/CUnit[1]"));
    for(const auto &value:values(QStringLiteral("Button"))) {
        emptyName |= value.known && value.raw.isEmpty()
            && value.presence==sc2dh::ValuePresence::Present
            && value.field.path.endsWith(QStringLiteral("/Name[1]"));
        falseFlag |= value.known && value.raw==QStringLiteral("false")
            && value.presence==sc2dh::ValuePresence::Present
            && value.field.path.endsWith(QStringLiteral("/TintRacially[1]"));
    }
    QVERIFY(parentZero);QVERIFY(childZero);QVERIFY(defaultNine);QVERIFY(emptyName);QVERIFY(falseFlag);
    QVERIFY(values(QStringLiteral("AbsentButton")).isEmpty());
}

void CoreTests::rootScalarAttributeCleanupRequiresResolvedProvenance()
{
    QTemporaryDir dir; QString error; AnalysisResult analysis;
    const QString path=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    QVERIFY(writeTextFile(path,QByteArrayLiteral(
        "<Catalog><CUnit id=\"Parent\" LifeMax=\"100\"/>"
        "<CUnit id=\"Child\" parent=\"Parent\" LifeMax=\"100\"/>"
        "<CUnit id=\"Inherited\" parent=\"Parent\"/>"
        "</Catalog>")));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    bool childValue=false,inheritedValue=false,safeCandidate=false;
    for(const auto &node:analysis.nodes) {
        if(node.id!=QStringLiteral("Child") && node.id!=QStringLiteral("Inherited")) continue;
        for(const auto &value:node.resolvedValues) {
            if(value.field.carrier!=QStringLiteral("LifeMax") || value.effective!=QStringLiteral("100")) continue;
            if(node.id==QStringLiteral("Child"))
                childValue=value.known && value.declaration.object.id==QStringLiteral("Child")
                    && value.field.path==node.originalLocation && value.declaration.source==path;
            else inheritedValue=value.known && value.declaration.object.id==QStringLiteral("Parent")
                && value.field.path.endsWith(QStringLiteral("/CUnit[1]"));
        }
    }
    for(const auto &candidate:analysis.deepCleanupCandidates)
        if(candidate.kind==DeepCleanupKind::RedundantDefaultField
            && candidate.label==QStringLiteral("Child.LifeMax"))
            safeCandidate=candidate.state==CandidateState::Safe;
    QVERIFY(childValue); QVERIFY(inheritedValue); QVERIFY(safeCandidate);

    QTemporaryDir ambiguousDir; AnalysisResult ambiguous;
    QVERIFY(writeTextFile(QDir(ambiguousDir.path()).filePath(QStringLiteral("Data.xml")),QByteArrayLiteral(
        "<Catalog><CUnit id=\"Parent\" LifeMax=\"100\"/>"
        "<CUnit id=\"Parent\" LifeMax=\"100\"/>"
        "<CUnit id=\"Child\" parent=\"Parent\" LifeMax=\"100\"/>"
        "</Catalog>")));
    QVERIFY2(FolderAnalyzer().analyzeFolder(ambiguousDir.path(),{},&ambiguous,&error),qPrintable(error));
    bool ambiguousCandidate=false;
    for(const auto &candidate:ambiguous.deepCleanupCandidates)
        if(candidate.kind==DeepCleanupKind::RedundantDefaultField
            && candidate.label==QStringLiteral("Child.LifeMax")) {
            ambiguousCandidate=true;
            QVERIFY(candidate.state!=CandidateState::Safe);
        }
    QVERIFY(ambiguousCandidate);

    QTemporaryDir mixedDir; AnalysisResult mixed;
    QVERIFY(writeTextFile(QDir(mixedDir.path()).filePath(QStringLiteral("Data.xml")),QByteArrayLiteral(
        "<Catalog><CUnit id=\"Parent\" LifeMax=\"100\"/>"
        "<CUnit id=\"Child\" parent=\"Parent\" LifeMax=\"100\"><LifeMax value=\"100\"/></CUnit>"
        "</Catalog>")));
    QVERIFY2(FolderAnalyzer().analyzeFolder(mixedDir.path(),{},&mixed,&error),qPrintable(error));
    bool mixedCandidate=false;
    for(const auto &candidate:mixed.deepCleanupCandidates)
        if(candidate.kind==DeepCleanupKind::RedundantDefaultField
            && candidate.label==QStringLiteral("Child.LifeMax")) {
            mixedCandidate=true;
            QVERIFY(candidate.state!=CandidateState::Safe);
        }
    QVERIFY(mixedCandidate);
}

void CoreTests::unsupportedScalarDuplicateAndRemovedStayUnknown()
{
    QTemporaryDir dir;QString error;AnalysisResult analysis;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Data.xml")),QByteArrayLiteral(
        "<Catalog><CUnit id=\"Parent\"><LifeMax value=\"100\"/><LifeMax value=\"100\"/></CUnit>"
        "<CUnit id=\"Child\" parent=\"Parent\"><LifeMax value=\"100\"/></CUnit>"
        "<CButton id=\"Removed\"><Name removed=\"1\"/></CButton></Catalog>")));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    bool duplicateUnknown=false,removedUnknown=false,childCleanupSafe=false;
    for(const auto &node:analysis.nodes) {
        if(node.id==QStringLiteral("Parent"))
            for(const auto &value:node.resolvedValues)
                if(value.field.path.endsWith(QStringLiteral("/LifeMax[2]")))
                    duplicateUnknown=!value.known && value.presence==sc2dh::ValuePresence::Unknown;
        if(node.id==QStringLiteral("Removed"))
            for(const auto &value:node.resolvedValues)
                if(value.field.path.endsWith(QStringLiteral("/Name[1]")))
                    removedUnknown=!value.known && value.presence==sc2dh::ValuePresence::Removed;
    }
    for(const auto &candidate:analysis.deepCleanupCandidates)
        if(candidate.kind==DeepCleanupKind::RedundantDefaultNode
            && candidate.label==QStringLiteral("Child.LifeMax"))
            childCleanupSafe=candidate.state==CandidateState::Safe;
    QVERIFY(duplicateUnknown);QVERIFY(removedUnknown);QVERIFY(!childCleanupSafe);
}

void CoreTests::schemaCacheDetectsIncompatibleIndex()
{
    QTemporaryDir data, schema;
    QVERIFY(data.isValid()); QVERIFY(schema.isValid());
    QVERIFY(writeTextFile(QDir(data.path()).filePath(QStringLiteral("EffectData.xml")), QByteArrayLiteral("<Catalog><CEffectDamage id=\"Unused\"/></Catalog>")));
    AnalysisResult first; QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(data.path(), {}, &first, &error), qPrintable(error));
    QCOMPARE(first.completeness, AnalysisCompleteness::Complete);
    struct RestoreCwd { QString path; ~RestoreCwd() { QDir::setCurrent(path); } } restore{QDir::currentPath()};
    QVERIFY(QDir(schema.path()).mkdir(QStringLiteral("resources")));
    QString activeIndex = QCoreApplication::applicationDirPath() + QStringLiteral("/resources/catalog_type_index.json");
    struct RestoreIndex {
        QString path; QByteArray bytes;
        ~RestoreIndex() { if(!path.isEmpty()) { QFile file(path); if(file.open(QIODevice::WriteOnly)) file.write(bytes); } }
    } restoreIndex;
    if (QFileInfo::exists(activeIndex)) {
        QFile index(activeIndex); QVERIFY(index.open(QIODevice::ReadOnly));
        restoreIndex.path=activeIndex; restoreIndex.bytes=index.readAll(); index.close();
    } else activeIndex=QDir(schema.path()).filePath(QStringLiteral("resources/catalog_type_index.json"));
    QVERIFY(writeTextFile(activeIndex, QByteArrayLiteral("{\"format\":\"incompatible\"}")));
    QVERIFY(QDir::setCurrent(schema.path()));
    const auto stale=canApplyDestructiveChanges(first);
    QVERIFY(!stale.allowed);
    QCOMPARE(stale.errorCode, OperationErrorCode::SourceChanged);
    AnalysisResult second;
    QVERIFY2(FolderAnalyzer().analyzeFolder(data.path(), {}, &second, &error), qPrintable(error));
    QCOMPARE(second.completeness, AnalysisCompleteness::Partial);
    for(const auto &candidate:second.unusedCandidates) QVERIFY(candidate.state!=CandidateState::Safe);
}


void CoreTests::catalogIdentityRemovalRetainsOtherCatalog()
{
    QTemporaryDir dir;
    const QString path=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    QVERIFY(writeTextFile(path,QByteArrayLiteral("<Catalog><CEffectDamage id=\"Shared\"/><CActorModel id=\"Shared\"/><CEffectSet id=\"Root\"><EffectArray value=\"Shared\"/></CEffectSet></Catalog>")));
    AnalysisResult analysis; QString error;
    FolderAnalyzer analyzer;
    QVERIFY(analyzer.analyzeFolder(dir.path(),{},&analysis,&error));
    int actor=-1;
    for(int i=0;i<analysis.nodes.size();++i) if(analysis.nodes[i].elementName==QStringLiteral("CActorModel")) actor=i;
    QVERIFY(actor>=0);
    QString backup; QStringList changed; int removed=0,skipped=0;
    QVERIFY2(analyzer.applySelectedChanges(analysis,{actor},dir.path(),{},&backup,&error,&changed,&removed,&skipped),qPrintable(error));
    QCOMPARE(removed,1);
    QFile result(path); QVERIFY(result.open(QIODevice::ReadOnly)); const auto output=result.readAll();
    QVERIFY(output.contains("CEffectDamage id=\"Shared\""));
    QVERIFY(output.contains("EffectArray value=\"Shared\""));
    QVERIFY(!output.contains("CActorModel"));
}
void CoreTests::requirementNodeCatalogIsDistinct()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Data.xml")),QByteArrayLiteral("<Catalog><CRequirement id=\"Root\"><NodeArray index=\"Use\" Link=\"Shared\"/></CRequirement><CRequirementAnd id=\"Shared\"/><CRequirement id=\"Shared\"/></Catalog>")));
    AnalysisResult analysis;QString error;
    QVERIFY(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error));
    for(const auto &candidate:analysis.unusedCandidates) {
        const auto &node=analysis.nodes[candidate.nodeIndex];
        if(node.elementName==QStringLiteral("CRequirementAnd")) QVERIFY(candidate.state!=CandidateState::Safe);
        if(node.elementName==QStringLiteral("CRequirement") && node.id==QStringLiteral("Shared")) QCOMPARE(candidate.state,CandidateState::Safe);
    }
}
void CoreTests::mutableGalaxyVariableDoesNotProveUnused()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("UnitData.xml")),QByteArrayLiteral("<Catalog><CUnit id=\"AuditOne\"/><CUnit id=\"AuditTwo\"/><CEffectDamage id=\"Independent\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("MapScript.galaxy")),QByteArrayLiteral("void Audit() { string id=\"AuditOne\"; id=GetDynamicId(); UnitCreate(1,id,0,1,Point(0,0),0); }")));
    AnalysisResult analysis;QString error;
    QVERIFY(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error));
    for(const auto &candidate:analysis.unusedCandidates) {
        const auto &node=analysis.nodes[candidate.nodeIndex];
        if(node.elementName==QStringLiteral("CUnit")) { QVERIFY(candidate.state!=CandidateState::Safe); QCOMPARE(candidate.removalSafety,RemovalSafety::Unknown); }
        if(node.id==QStringLiteral("Independent")) QCOMPARE(candidate.state,CandidateState::Safe);
    }
}
void CoreTests::oversizedGalaxySourceBlocksFalseSafe()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("UnitData.xml")),QByteArrayLiteral("<Catalog><CUnit id=\"AuditSpawn\"/></Catalog>")));
    QByteArray script(17*1024*1024,' ');
    script += "void Audit() { UnitCreate(1,\"Audit\" + \"Spawn\",0,1,Point(0,0),0); }";
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("MapScript.galaxy")),script));
    AnalysisResult analysis;QString error;
    QVERIFY(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error));
    QCOMPARE(analysis.completeness,AnalysisCompleteness::Partial);
    for(const auto &candidate:analysis.unusedCandidates) QVERIFY(candidate.state!=CandidateState::Safe);
}


void CoreTests::catalogRemovalChecksIncomingDeclarationIdentity()
{
    QTemporaryDir dir;
    const QString path=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    QVERIFY(writeTextFile(path,QByteArrayLiteral("<Catalog><CEffectSet id=\"AuditSource\"><EffectArray value=\"AuditTarget\"/></CEffectSet><CEffectDamage id=\"AuditTarget\"/><CActorModel id=\"AuditSource\"/><CActorModel id=\"AuditTarget\"/></Catalog>")));
    AnalysisResult analysis;QString error;FolderAnalyzer analyzer;
    QVERIFY(analyzer.analyzeFolder(dir.path(),{},&analysis,&error));
    QVector<int> selected;
    for(int i=0;i<analysis.nodes.size();++i) {
        const auto &node=analysis.nodes[i];
        if(node.elementName==QStringLiteral("CEffectDamage") || (node.elementName==QStringLiteral("CActorModel") && node.id==QStringLiteral("AuditSource"))) selected.append(i);
    }
    QCOMPARE(selected.size(),2);
    QString backup;QStringList changed;int removed=0,skipped=0;
    QVERIFY2(analyzer.applySelectedChanges(analysis,selected,dir.path(),{},&backup,&error,&changed,&removed,&skipped),qPrintable(error));
    QCOMPARE(removed,1);QCOMPARE(skipped,1);
    QFile result(path);QVERIFY(result.open(QIODevice::ReadOnly));const auto output=result.readAll();
    QVERIFY(output.contains("CEffectDamage id=\"AuditTarget\""));
    QVERIFY(output.contains("EffectArray value=\"AuditTarget\""));
    QVERIFY(!output.contains("CActorModel id=\"AuditSource\""));
}


void CoreTests::declaredDependencyIsNotAssumedLoaded()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("EffectData.xml")),QByteArrayLiteral("<Catalog><CEffectDamage id=\"AuditUnused\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("DocumentInfo")),QByteArrayLiteral("<DocInfo><Dependencies><Value>Missing.SC2Mod</Value></Dependencies></DocInfo>")));
    AnalysisResult analysis;QString error;
    QVERIFY(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error));
    QCOMPARE(analysis.completeness,AnalysisCompleteness::Partial);
    QVERIFY(analysis.incompleteSources.join(QStringLiteral("\n")).contains(QStringLiteral("Missing.SC2Mod")));
    for(const auto &candidate:analysis.unusedCandidates) QVERIFY(candidate.state!=CandidateState::Safe);
}
void CoreTests::declaredDependenciesRetainOrderAndFallback()
{
    QTemporaryDir dir; QVERIFY(dir.isValid());
    const QString documentInfo=QDir(dir.path()).filePath(QStringLiteral("DocumentInfo"));
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("EffectData.xml")),
        QByteArrayLiteral("<Catalog><CEffectDamage id=\"Unused\"/></Catalog>")));
    QVERIFY(writeTextFile(documentInfo,QByteArrayLiteral(
        "<DocInfo><Dependencies>"
        "<Value>bnet:Mercs Mod LOTV/0.0/236774,file:Mods\\Mercs\\mercsmod.SC2Mod</Value>"
        "<Value>file:Mods\\Extra.SC2Mod</Value>"
        "<Value>bnet:Other Mod/0.0/123</Value>"
        "</Dependencies></DocInfo>")));
    AnalysisResult analysis; QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    QCOMPARE(analysis.declaredDependencies.size(),3);
    QCOMPARE(analysis.declaredDependencies[0].sourceFile,documentInfo);
    QCOMPARE(analysis.declaredDependencies[0].ordinal,0);
    QCOMPARE(analysis.declaredDependencies[0].raw,
        QStringLiteral("bnet:Mercs Mod LOTV/0.0/236774,file:Mods\\Mercs\\mercsmod.SC2Mod"));
    QCOMPARE(analysis.declaredDependencies[0].bnetHandle,QStringLiteral("Mercs Mod LOTV/0.0/236774"));
    QCOMPARE(analysis.declaredDependencies[0].fileFallback,QStringLiteral("Mods/Mercs/mercsmod.SC2Mod"));
    QCOMPARE(analysis.declaredDependencies[1].ordinal,1);
    QCOMPARE(analysis.declaredDependencies[1].bnetHandle,QString());
    QCOMPARE(analysis.declaredDependencies[1].fileFallback,QStringLiteral("Mods/Extra.SC2Mod"));
    QCOMPARE(analysis.declaredDependencies[2].ordinal,2);
    QCOMPARE(analysis.declaredDependencies[2].bnetHandle,QStringLiteral("Other Mod/0.0/123"));
    QCOMPARE(analysis.declaredDependencies[2].fileFallback,QString());
    QVERIFY(!analysis.dependencyGraphComplete);
    QCOMPARE(analysis.completeness,AnalysisCompleteness::Partial);
}

void CoreTests::explicitDependencyRootsTraceTransitiveCycleAndHashSources()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive fixture is unavailable.");
#else
    QTemporaryDir dir; QVERIFY(dir.isValid()); QString error;
    const QString map=QDir(dir.path()).filePath(QStringLiteral("Map"));
    const QString install=QDir(dir.path()).filePath(QStringLiteral("Install"));
    QVERIFY(QDir().mkpath(map));
    QVERIFY(QDir().mkpath(QDir(install).filePath(QStringLiteral("Mods"))));
    QVERIFY(writeTextFile(QDir(map).filePath(QStringLiteral("Data.xml")),
        QByteArrayLiteral("<Catalog><CUnit id=\"Local\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(map).filePath(QStringLiteral("DocumentInfo")),
        QByteArrayLiteral("<DocInfo><Dependencies><Value>file:Mods/A.SC2Mod</Value></Dependencies></DocInfo>")));
    const QString a=QDir(install).filePath(QStringLiteral("Mods/A.SC2Mod"));
    const QString b=QDir(install).filePath(QStringLiteral("Mods/B.SC2Mod"));
    const QByteArray componentList=QByteArrayLiteral(
        "<Components><DataComponent Type=\"gada\">GameData</DataComponent></Components>");
    QVERIFY2(createTestMpqArchive(a,{{QStringLiteral("DocumentInfo"),QByteArrayLiteral(
        "<DocInfo><Dependencies><Value>file:Mods/B.SC2Mod</Value></Dependencies></DocInfo>")},
        {QStringLiteral("ComponentList.SC2Components"),componentList},
        {QStringLiteral("Base.SC2Data/GameData/UnitData.xml"),QByteArrayLiteral(
            "<Catalog><CUnit id=\"DependencyA\"/></Catalog>")}},&error),qPrintable(error));
    QVERIFY2(createTestMpqArchive(b,{{QStringLiteral("DocumentInfo"),QByteArrayLiteral(
        "<DocInfo><Dependencies><Value>file:Mods/A.SC2Mod</Value></Dependencies></DocInfo>")},
        {QStringLiteral("ComponentList.SC2Components"),componentList},
        {QStringLiteral("Base.SC2Data/GameData/UnitData.xml"),QByteArrayLiteral(
            "<Catalog><CUnit id=\"DependencyB\"/></Catalog>")}},&error),qPrintable(error));
    AnalysisResult analysis;
    QVERIFY2(FolderAnalyzer().analyzeFolder(map,{},&analysis,&error,{}, {},{install}),qPrintable(error));
    QCOMPARE(analysis.dependencySources.size(),3);
    QCOMPARE(analysis.dependencySources[0].status,DependencySourceStatus::Located);
    QCOMPARE(analysis.dependencySources[1].status,DependencySourceStatus::Located);
    QCOMPARE(analysis.dependencySources[2].status,DependencySourceStatus::Cycle);
    QCOMPARE(analysis.dependencySources[0].depth,0);
    QCOMPARE(analysis.dependencySources[1].depth,1);
    QCOMPARE(analysis.dependencySources[2].depth,2);
    QCOMPARE(analysis.dependencySources[0].sourcePath,QDir::fromNativeSeparators(QFileInfo(a).canonicalFilePath()));
    QCOMPARE(analysis.dependencySources[1].sourcePath,QDir::fromNativeSeparators(QFileInfo(b).canonicalFilePath()));
    QCOMPARE(analysis.dependencySources[1].declaration.sourceFile,
        analysis.dependencySources[0].sourcePath+QStringLiteral("::DocumentInfo"));
    QCOMPARE(analysis.nodes.size(),1);
    QCOMPARE(analysis.nodes[0].id,QStringLiteral("Local"));
    QCOMPARE(analysis.dependencyLayers.size(),2);
    QCOMPARE(analysis.dependencyLayers[0].sourcePath,analysis.dependencySources[0].sourcePath);
    QCOMPARE(analysis.dependencyLayers[1].sourcePath,analysis.dependencySources[1].sourcePath);
    for(int index=0;index<2;++index) {
        const auto &layer=analysis.dependencyLayers[index];
        QVERIFY(layer.activeGameData);
        QVERIFY(layer.issues.isEmpty());
        QCOMPARE(layer.gameDataEntries.size(),1);
        QCOMPARE(layer.nodes.size(),1);
        QCOMPARE(layer.nodes[0].id,index==0 ? QStringLiteral("DependencyA") : QStringLiteral("DependencyB"));
        QVERIFY(layer.nodes[0].sourceFile.startsWith(layer.sourcePath+QStringLiteral("::")));
    }
    for(const QString &path:{a,b}) {
        const SourceRevision expected=captureSourceRevision(path,&error);
        QVERIFY2(error.isEmpty(),qPrintable(error));
        QVERIFY(!expected.sha256.isEmpty());
        bool recorded=false;
        for(const auto &revision:analysis.sourceRevisions)
            if(revision.filePath==path) recorded=revision.sha256==expected.sha256;
        QVERIFY(recorded);
    }
    QFile changed(b); QVERIFY(changed.open(QIODevice::WriteOnly|QIODevice::Append));
    QVERIFY(changed.write("external edit")>0); changed.close();
    bool staleDependencyDetected=false;
    for(const auto &revision:analysis.sourceRevisions)
        if(revision.filePath==b) staleDependencyDetected=!sourceRevisionMatches(revision);
    QVERIFY(staleDependencyDetected);
    QVERIFY(!analysis.dependencySourcesLocated);
    QVERIFY(analysis.hypotheticalLayerOrder.isEmpty());
    QVERIFY(!analysis.dependencyGraphComplete);
    QCOMPARE(analysis.completeness,AnalysisCompleteness::Partial);
#endif
}

void CoreTests::explicitHandleMappingsLocateTransitiveDependencies()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive fixture is unavailable.");
#else
    QTemporaryDir dir; QVERIFY(dir.isValid()); QString error;
    const QString map=QDir(dir.path()).filePath(QStringLiteral("Map"));
    const QString install=QDir(dir.path()).filePath(QStringLiteral("Install"));
    QVERIFY(QDir().mkpath(map));
    QVERIFY(QDir().mkpath(QDir(install).filePath(QStringLiteral("Mods"))));
    QVERIFY(writeTextFile(QDir(map).filePath(QStringLiteral("Data.xml")),
        QByteArrayLiteral("<Catalog><CUnit id=\"Local\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(map).filePath(QStringLiteral("DocumentInfo")),
        QByteArrayLiteral("<DocInfo><Dependencies><Value>bnet:Only Handle/0.0/1</Value></Dependencies></DocInfo>")));
    const QString a=QDir(install).filePath(QStringLiteral("Mods/A.SC2Mod"));
    const QString b=QDir(install).filePath(QStringLiteral("Mods/B.SC2Mod"));
    const QByteArray components=QByteArrayLiteral(
        "<Components><DataComponent Type=\"gada\">GameData</DataComponent></Components>");
    QVERIFY2(createTestMpqArchive(a,{{QStringLiteral("DocumentInfo"),QByteArrayLiteral(
        "<DocInfo><Dependencies><Value>bnet:Child Handle/0.0/2</Value></Dependencies></DocInfo>")},
        {QStringLiteral("ComponentList.SC2Components"),components},
        {QStringLiteral("Base.SC2Data/GameData.xml"),QByteArrayLiteral(
            "<Includes><Catalog path=\"GameData/UnitData.xml\"/></Includes>")},
        {QStringLiteral("Base.SC2Data/GameData/UnitData.xml"),QByteArrayLiteral(
            "<Catalog><CUnit id=\"DependencyA\"/></Catalog>")},
        {QStringLiteral("Base.SC2Data/GameData/UnusedData.xml"),QByteArrayLiteral(
            "<Catalog><CUnit id=\"UnlistedDependency\"/></Catalog>")}},&error),qPrintable(error));
    QVERIFY2(createTestMpqArchive(b,{{QStringLiteral("DocumentInfo"),QByteArrayLiteral("<DocInfo/>")},
        {QStringLiteral("ComponentList.SC2Components"),components},
        {QStringLiteral("Base.SC2Data/GameData.xml"),QByteArrayLiteral(
            "<Includes><Catalog path=\"GameData/UnitData.xml\"/></Includes>")},
        {QStringLiteral("Base.SC2Data/GameData/UnitData.xml"),QByteArrayLiteral(
            "<Catalog><CUnit id=\"DependencyB\"/></Catalog>")}},&error),qPrintable(error));
    const QHash<QString,QString> mappings{
        {QStringLiteral("ONLY HANDLE/0.0/1"),QStringLiteral("Mods/A.SC2Mod")},
        {QStringLiteral("Child Handle/0.0/2"),QStringLiteral("Mods/B.SC2Mod")}};
    AnalysisResult analysis;
    QVERIFY2(FolderAnalyzer().analyzeFolder(map,{},&analysis,&error,{}, {},{install},mappings),qPrintable(error));
    QCOMPARE(analysis.dependencySources.size(),2);
    QCOMPARE(analysis.dependencyLayers.size(),2);
    for(int index=0;index<2;++index) {
        const auto &source=analysis.dependencySources[index];
        QCOMPARE(source.status,DependencySourceStatus::Located);
        QVERIFY(source.explicitHandleMapping);
        QVERIFY(source.declaration.fileFallback.isEmpty());
        QCOMPARE(source.resolvedFileFallback,index==0 ? QStringLiteral("Mods/A.SC2Mod") : QStringLiteral("Mods/B.SC2Mod"));
        QVERIFY(!source.sha256.isEmpty());
        QVERIFY(analysis.dependencyLayers[index].activeGameData);
        QVERIFY(analysis.dependencyLayers[index].includeManifestPresent);
        QCOMPARE(analysis.dependencyLayers[index].nodes.size(),1);
    }
    QCOMPARE(analysis.dependencyLayers[0].inactiveGameDataEntries.size(),1);
    QCOMPARE(QString(analysis.dependencyLayers[0].inactiveGameDataEntries[0]).replace('\\','/'),
             QStringLiteral("Base.SC2Data/GameData/UnusedData.xml"));
    QCOMPARE(analysis.dependencySources[1].depth,1);
    QVERIFY(analysis.dependencySourcesLocated);
    QCOMPARE(analysis.hypotheticalLayerOrder.size(),3);
    QCOMPARE(analysis.hypotheticalLayerOrder[0],analysis.dependencySources[1].sourcePath);
    QCOMPARE(analysis.hypotheticalLayerOrder[1],analysis.dependencySources[0].sourcePath);
    QCOMPARE(analysis.hypotheticalLayerOrder[2],map);
    QVERIFY(!analysis.dependencyGraphComplete);
    QCOMPARE(analysis.completeness,AnalysisCompleteness::Partial);

    AnalysisResult unsafe;
    QVERIFY2(FolderAnalyzer().analyzeFolder(map,{},&unsafe,&error,{}, {},{install},
        {{QStringLiteral("Only Handle/0.0/1"),QStringLiteral("../Outside.SC2Mod")}}),qPrintable(error));
    QCOMPARE(unsafe.dependencySources.size(),1);
    QCOMPARE(unsafe.dependencySources[0].status,DependencySourceStatus::InvalidFallback);
    QVERIFY(unsafe.dependencyLayers.isEmpty());
    QVERIFY(!unsafe.dependencySourcesLocated);
    QVERIFY(unsafe.hypotheticalLayerOrder.isEmpty());
#endif
}

void CoreTests::folderDependencyLayersAreReadAndPinnedWithoutAssumingPrecedence()
{
    QTemporaryDir dir; QVERIFY(dir.isValid());
    const QString top=QDir(dir.path()).filePath(QStringLiteral("Top.SC2Mod"));
    const QString a=QDir(dir.path()).filePath(QStringLiteral("Mods/A.SC2Mod"));
    const QString b=QDir(dir.path()).filePath(QStringLiteral("Mods/B.SC2Mod"));
    const QByteArray components=QByteArrayLiteral(
        "<Components><DataComponent Type=\"gada\">GameData</DataComponent></Components>");
    const QByteArray includes=QByteArrayLiteral(
        "<Includes><Catalog path=\"GameData/UnitData.xml\"/></Includes>");
    for(const QString &path:{top,a,b}) {
        QVERIFY(QDir().mkpath(QDir(path).filePath(QStringLiteral("Base.SC2Data/GameData"))));
        QVERIFY(writeTextFile(QDir(path).filePath(QStringLiteral("ComponentList.SC2Components")),components));
        QVERIFY(writeTextFile(QDir(path).filePath(QStringLiteral("Base.SC2Data/GameData.xml")),includes));
    }
    QVERIFY(writeTextFile(QDir(top).filePath(QStringLiteral("DocumentInfo")),QByteArrayLiteral(
        "<DocInfo><Dependencies><Value>file:Mods/B.SC2Mod</Value>"
        "<Value>file:Mods/A.SC2Mod</Value></Dependencies></DocInfo>")));
    QVERIFY(writeTextFile(QDir(a).filePath(QStringLiteral("DocumentInfo")),QByteArrayLiteral("<DocInfo/>")));
    QVERIFY(writeTextFile(QDir(b).filePath(QStringLiteral("DocumentInfo")),QByteArrayLiteral("<DocInfo/>")));
    for(const auto &item:QVector<QPair<QString,QByteArray>>{{top,"330"},{a,"110"},{b,"220"}}) {
        const QByteArray xml=QByteArray("<Catalog><CUnit id=\"SC2DHOverrideProbe\"><LifeMax value=\"")
            +item.second+QByteArrayLiteral("\"/></CUnit></Catalog>");
        QVERIFY(writeTextFile(QDir(item.first).filePath(QStringLiteral("Base.SC2Data/GameData/UnitData.xml")),xml));
    }
    AnalysisResult analysis; QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(top,{},&analysis,&error,{}, {},{dir.path()}),qPrintable(error));
    QCOMPARE(analysis.dependencySources.size(),2);
    QCOMPARE(analysis.dependencyLayers.size(),2);
    for(int index=0;index<2;++index) {
        QCOMPARE(analysis.dependencySources[index].status,DependencySourceStatus::Located);
        QVERIFY(analysis.dependencyLayers[index].activeGameData);
        QVERIFY(analysis.dependencyLayers[index].issues.isEmpty());
        QCOMPARE(analysis.dependencyLayers[index].nodes.size(),1);
    }
    QVERIFY(analysis.dependencySourcesLocated);
    QVERIFY(!analysis.dependencyGraphComplete);
    QCOMPARE(analysis.completeness,AnalysisCompleteness::Partial);
    QCOMPARE(analysis.editorLayeredScalars.size(),1);
    QCOMPARE(analysis.editorLayeredScalars.first().value,QStringLiteral("330"));
    QVERIFY(analysis.editorLayeredScalars.first().selectedDeclaration.source.contains(top));
    bool foundPinnedFolder=false;
    for(const SourceRevision &revision:analysis.sourceRevisions) {
        if(revision.filePath==b) {
            foundPinnedFolder=true;
            QVERIFY(!revision.sha256.isEmpty());
            QVERIFY(sourceRevisionMatches(revision,&error));
            QVERIFY(writeTextFile(QDir(b).filePath(QStringLiteral("Extra.txt")),QByteArrayLiteral("new file")));
            QVERIFY(!sourceRevisionMatches(revision,&error));
        }
    }
    QVERIFY(foundPinnedFolder);

    const QByteArray absoluteDocument=QByteArrayLiteral("<DocInfo><Dependencies><Value>file:")
        +QDir::fromNativeSeparators(b).toUtf8()
        +QByteArrayLiteral("</Value><Value>file:")
        +QDir::fromNativeSeparators(a).toUtf8()
        +QByteArrayLiteral("</Value></Dependencies></DocInfo>");
    QVERIFY(writeTextFile(QDir(top).filePath(QStringLiteral("DocumentInfo")),absoluteDocument));
    AnalysisResult absoluteAnalysis;
    QVERIFY2(FolderAnalyzer().analyzeFolder(top,{},&absoluteAnalysis,&error,{}, {},{dir.path()}),qPrintable(error));
    QCOMPARE(absoluteAnalysis.dependencySources.size(),2);
    QCOMPARE(absoluteAnalysis.dependencyLayers.size(),2);
    QVERIFY(absoluteAnalysis.dependencySourcesLocated);
    QVERIFY(!absoluteAnalysis.dependencyGraphComplete);
    QCOMPARE(absoluteAnalysis.completeness,AnalysisCompleteness::Partial);
    QCOMPARE(absoluteAnalysis.editorLayeredScalars.size(),1);
    QCOMPARE(absoluteAnalysis.editorLayeredScalars.first().value,QStringLiteral("330"));

    const QString unitData=QStringLiteral("Base.SC2Data/GameData/UnitData.xml");
    QVERIFY(writeTextFile(QDir(top).filePath(unitData),QByteArrayLiteral("<Catalog/>")));
    AnalysisResult ba;
    QVERIFY2(FolderAnalyzer().analyzeFolder(top,{},&ba,&error,{}, {},{dir.path()}),qPrintable(error));
    QCOMPARE(ba.editorLayeredScalars.size(),1);
    QCOMPARE(ba.editorLayeredScalars.first().value,QStringLiteral("110"));
    QVERIFY(ba.editorLayeredScalars.first().selectedDeclaration.source.contains(a));
    QVERIFY(!ba.dependencyGraphComplete);
    const QByteArray reversedDocument=QByteArrayLiteral("<DocInfo><Dependencies><Value>file:")
        +QDir::fromNativeSeparators(a).toUtf8()
        +QByteArrayLiteral("</Value><Value>file:")
        +QDir::fromNativeSeparators(b).toUtf8()
        +QByteArrayLiteral("</Value></Dependencies></DocInfo>");
    QVERIFY(writeTextFile(QDir(top).filePath(QStringLiteral("DocumentInfo")),reversedDocument));
    AnalysisResult ab;
    QVERIFY2(FolderAnalyzer().analyzeFolder(top,{},&ab,&error,{}, {},{dir.path()}),qPrintable(error));
    QCOMPARE(ab.editorLayeredScalars.size(),1);
    QCOMPARE(ab.editorLayeredScalars.first().value,QStringLiteral("220"));
    QVERIFY(ab.editorLayeredScalars.first().selectedDeclaration.source.contains(b));
    QVERIFY(!ab.dependencyGraphComplete);

    QVERIFY(QFile::remove(QDir(a).filePath(QStringLiteral("Base.SC2Data/GameData.xml"))));
    QVERIFY(QFile::remove(QDir(b).filePath(QStringLiteral("Base.SC2Data/GameData.xml"))));
    AnalysisResult noDependencyManifest;
    QVERIFY2(FolderAnalyzer().analyzeFolder(top,{},&noDependencyManifest,&error,{}, {},{dir.path()}),qPrintable(error));
    QCOMPARE(noDependencyManifest.editorLayeredScalars.size(),1);
    QCOMPARE(noDependencyManifest.editorLayeredScalars.first().value,QStringLiteral("220"));

    QVERIFY(writeTextFile(QDir(a).filePath(unitData),QByteArrayLiteral(
        "<Catalog><CUnit id=\"SC2DHOverrideProbe\" parent=\"Other\"><LifeMax value=\"110\"/></CUnit></Catalog>")));
    AnalysisResult unsupportedParent;
    QVERIFY2(FolderAnalyzer().analyzeFolder(top,{},&unsupportedParent,&error,{}, {},{dir.path()}),qPrintable(error));
    QVERIFY(unsupportedParent.editorLayeredScalars.isEmpty());
    QVERIFY(writeTextFile(QDir(a).filePath(unitData),QByteArrayLiteral(
        "<Catalog><CUnit id=\"SC2DHOverrideProbe\"><LifeMax value=\"110\"/></CUnit></Catalog>")));
    QVERIFY(writeTextFile(QDir(b).filePath(unitData),QByteArrayLiteral(
        "<Catalog><CUnit id=\"SC2DHOverrideProbe\"><LifeMax value=\"220\"/></CUnit>"
        "<CUnit id=\"Unrelated\"/></Catalog>")));
    AnalysisResult extraActiveObject;
    QVERIFY2(FolderAnalyzer().analyzeFolder(top,{},&extraActiveObject,&error,{}, {},{dir.path()}),qPrintable(error));
    QVERIFY(extraActiveObject.editorLayeredScalars.isEmpty());

    QTemporaryDir outside; QVERIFY(outside.isValid());
    QVERIFY(writeTextFile(QDir(top).filePath(QStringLiteral("DocumentInfo")),
        QByteArrayLiteral("<DocInfo><Dependencies><Value>file:")
        +QDir::fromNativeSeparators(outside.path()).toUtf8()
        +QByteArrayLiteral("</Value></Dependencies></DocInfo>")));
    AnalysisResult rejected;
    QVERIFY2(FolderAnalyzer().analyzeFolder(top,{},&rejected,&error,{}, {},{dir.path()}),qPrintable(error));
    QCOMPARE(rejected.dependencySources.size(),1);
    QCOMPARE(rejected.dependencySources[0].status,DependencySourceStatus::InvalidFallback);
    QVERIFY(rejected.dependencyLayers.isEmpty());
}

void CoreTests::ambiguousArchiveEntryDoesNotPickCaseVariant()
{
    const QString expected=QStringLiteral("Base.SC2Data/GameData/UnitData.xml");
    const QStringList entries{
        QStringLiteral("Base.SC2Data\\GameData\\UnitData.xml"),
        QStringLiteral("base.sc2data/gamedata/unitdata.XML")};
    QStringList issues;
    QVERIFY(sc2dh::uniqueArchiveEntry(entries,expected,QStringLiteral("Test.SC2Mod"),&issues).isEmpty());
    QCOMPARE(issues.size(),1);
    QVERIFY(issues.first().contains(QStringLiteral("2 case-insensitive matches")));
    issues.clear();
    QCOMPARE(sc2dh::uniqueArchiveEntry(entries.mid(0,1),expected,
                QStringLiteral("Test.SC2Mod"),&issues),entries.first());
    QVERIFY(issues.isEmpty());
    QVERIFY(sc2dh::uniqueArchiveEntry({},expected,QStringLiteral("Test.SC2Mod"),&issues,true).isEmpty());
    QVERIFY(issues.isEmpty());
    QVERIFY(sc2dh::uniqueArchiveEntry({QStringLiteral("DocumentInfo"),QStringLiteral("documentinfo")},
        QStringLiteral("DocumentInfo"),QStringLiteral("Test.SC2Mod"),&issues).isEmpty());
    QCOMPARE(issues.size(),1);
}

void CoreTests::explicitDependencyRootsRejectAmbiguityAndTraversal()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive fixture is unavailable.");
#else
    QTemporaryDir dir; QVERIFY(dir.isValid()); QString error;
    const QString map=QDir(dir.path()).filePath(QStringLiteral("Map"));
    const QString first=QDir(dir.path()).filePath(QStringLiteral("First"));
    const QString second=QDir(dir.path()).filePath(QStringLiteral("Second"));
    for(const QString &path:{map,QDir(first).filePath(QStringLiteral("Mods")),
                             QDir(second).filePath(QStringLiteral("Mods"))}) QVERIFY(QDir().mkpath(path));
    QVERIFY(writeTextFile(QDir(map).filePath(QStringLiteral("Data.xml")),
        QByteArrayLiteral("<Catalog><CUnit id=\"Local\"/></Catalog>")));
    const QString documentInfo=QDir(map).filePath(QStringLiteral("DocumentInfo"));
    QVERIFY(writeTextFile(documentInfo,QByteArrayLiteral(
        "<DocInfo><Dependencies><Value>file:Mods/A.SC2Mod</Value></Dependencies></DocInfo>")));
    for(const QString &root:{first,second})
        QVERIFY2(createTestMpqArchive(QDir(root).filePath(QStringLiteral("Mods/A.SC2Mod")),
            {{QStringLiteral("DocumentInfo"),QByteArrayLiteral("<DocInfo/>")}},&error),qPrintable(error));
    AnalysisResult ambiguous;
    QVERIFY2(FolderAnalyzer().analyzeFolder(map,{},&ambiguous,&error,{}, {},{first,second}),qPrintable(error));
    QCOMPARE(ambiguous.dependencySources.size(),1);
    QCOMPARE(ambiguous.dependencySources[0].status,DependencySourceStatus::Ambiguous);
    QVERIFY(ambiguous.dependencySources[0].sourcePath.isEmpty());
    QVERIFY(writeTextFile(documentInfo,QByteArrayLiteral(
        "<DocInfo><Dependencies><Value>file:../Outside.SC2Mod</Value></Dependencies></DocInfo>")));
    AnalysisResult escaping;
    QVERIFY2(FolderAnalyzer().analyzeFolder(map,{},&escaping,&error,{}, {},{first}),qPrintable(error));
    QCOMPARE(escaping.dependencySources.size(),1);
    QCOMPARE(escaping.dependencySources[0].status,DependencySourceStatus::InvalidFallback);
    QVERIFY(escaping.dependencySources[0].sourcePath.isEmpty());
#endif
}

void CoreTests::dependencyLayerWithoutComponentListIsNotActivated()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive fixture is unavailable.");
#else
    QTemporaryDir dir; QVERIFY(dir.isValid()); QString error;
    const QString map=QDir(dir.path()).filePath(QStringLiteral("Map"));
    const QString install=QDir(dir.path()).filePath(QStringLiteral("Install"));
    QVERIFY(QDir().mkpath(map));
    QVERIFY(QDir().mkpath(QDir(install).filePath(QStringLiteral("Mods"))));
    QVERIFY(writeTextFile(QDir(map).filePath(QStringLiteral("Data.xml")),
        QByteArrayLiteral("<Catalog><CUnit id=\"Local\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(map).filePath(QStringLiteral("DocumentInfo")),
        QByteArrayLiteral("<DocInfo><Dependencies><Value>file:Mods/NoList.SC2Mod</Value></Dependencies></DocInfo>")));
    QVERIFY2(createTestMpqArchive(QDir(install).filePath(QStringLiteral("Mods/NoList.SC2Mod")),
        {{QStringLiteral("DocumentInfo"),QByteArrayLiteral("<DocInfo/>")},
         {QStringLiteral("Base.SC2Data/GameData/UnitData.xml"),QByteArrayLiteral(
             "<Catalog><CUnit id=\"Unlisted\"/></Catalog>")}},&error),qPrintable(error));
    AnalysisResult analysis;
    QVERIFY2(FolderAnalyzer().analyzeFolder(map,{},&analysis,&error,{}, {},{install}),qPrintable(error));
    QCOMPARE(analysis.dependencyLayers.size(),1);
    QVERIFY(!analysis.dependencyLayers[0].activeGameData);
    QVERIFY(analysis.dependencyLayers[0].nodes.isEmpty());
    QVERIFY(analysis.dependencyLayers[0].issues.join(QLatin1Char('\n')).contains(QStringLiteral("component list")));
    QCOMPARE(analysis.completeness,AnalysisCompleteness::Partial);
#endif
}

void CoreTests::layeredDeclarationsPreserveCollisionsAndInvalidateLocalValues()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive fixture is unavailable.");
#else
    QTemporaryDir dir; QVERIFY(dir.isValid()); QString error;
    const QString map=QDir(dir.path()).filePath(QStringLiteral("Map"));
    const QString install=QDir(dir.path()).filePath(QStringLiteral("Install"));
    QVERIFY(QDir().mkpath(map));
    QVERIFY(QDir().mkpath(QDir(install).filePath(QStringLiteral("Mods"))));
    QVERIFY(writeTextFile(QDir(map).filePath(QStringLiteral("Data.xml")),QByteArrayLiteral(
        "<Catalog><CUnit id=\"Shared\"><LifeMax value=\"10\"/></CUnit>"
        "<CUnit id=\"Child\" parent=\"Shared\"/>"
        "<CUnit id=\"Unique\"><LifeMax value=\"5\"/></CUnit>"
        "<CButton id=\"ButtonParent\"><Name value=\"P\"/></CButton>"
        "<CButton id=\"ButtonChild\" parent=\"ButtonParent\"/>"
        "<CEffectDamage id=\"Shared\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(map).filePath(QStringLiteral("DocumentInfo")),QByteArrayLiteral(
        "<DocInfo><Dependencies><Value>file:Mods/Z.SC2Mod</Value>"
        "<Value>file:Mods/A.SC2Mod</Value></Dependencies></DocInfo>")));
    const QByteArray componentList=QByteArrayLiteral(
        "<Components><DataComponent Type=\"gada\">GameData</DataComponent></Components>");
    const QString a=QDir(install).filePath(QStringLiteral("Mods/Z.SC2Mod"));
    const QString b=QDir(install).filePath(QStringLiteral("Mods/A.SC2Mod"));
    QVERIFY2(createTestMpqArchive(a,{{QStringLiteral("DocumentInfo"),QByteArrayLiteral("<DocInfo/>")},
        {QStringLiteral("ComponentList.SC2Components"),componentList},
        {QStringLiteral("Base.SC2Data/GameData/UnitData.xml"),QByteArrayLiteral(
            "<Catalog><CUnit default=\"1\"><LifeMax value=\"20\"/></CUnit>"
            "<CUnit id=\"Shared\"><LifeMax value=\"30\"/></CUnit>"
            "<CButton id=\"ButtonParent\"><Name value=\"Other\"/></CButton></Catalog>")}},&error),qPrintable(error));
    QVERIFY2(createTestMpqArchive(b,{{QStringLiteral("DocumentInfo"),QByteArrayLiteral("<DocInfo/>")},
        {QStringLiteral("ComponentList.SC2Components"),componentList},
        {QStringLiteral("Base.SC2Data/GameData/UnitData.xml"),QByteArrayLiteral(
            "<Catalog><CUnit default=\"1\"><LifeMax value=\"40\"/></CUnit>"
            "<CUnit id=\"SHARED\"><LifeMax value=\"50\"/></CUnit></Catalog>")}},&error),qPrintable(error));
    AnalysisResult analysis;
    QVERIFY2(FolderAnalyzer().analyzeFolder(map,{},&analysis,&error,{}, {},{install}),qPrintable(error));
    QCOMPARE(analysis.nodes.size(),6);
    QCOMPARE(analysis.dependencyLayers.size(),2);
    const auto unitKey=sc2dh::catalogIdentityKey(QStringLiteral("CUnit"),QStringLiteral("Shared"));
    const auto effectKey=sc2dh::catalogIdentityKey(QStringLiteral("CEffectDamage"),QStringLiteral("Shared"));
    QCOMPARE(analysis.layeredNamedDeclarations.value(unitKey).size(),3);
    QCOMPARE(analysis.layeredNamedDeclarations.value(unitKey)[0].dependencyLayerIndex,0);
    QCOMPARE(analysis.layeredNamedDeclarations.value(unitKey)[1].dependencyLayerIndex,1);
    QCOMPARE(analysis.layeredNamedDeclarations.value(unitKey)[2].dependencyLayerIndex,-1);
    QCOMPARE(analysis.layeredNamedDeclarations.value(effectKey).size(),1);
    QCOMPARE(analysis.layeredNamedDeclarations.value(
        sc2dh::catalogIdentityKey(QStringLiteral("CButton"),QStringLiteral("ButtonParent"))).size(),2);
    QCOMPARE(analysis.layeredClassDefaults.value(QStringLiteral("cunit")).size(),2);
    QSet<QString> rawIds, sources;
    for(const auto &ref:analysis.layeredNamedDeclarations.value(unitKey)) {
        rawIds.insert(ref.rawId);
        sources.insert(ref.declaration.source);
        QCOMPARE(ref.declaration.object.catalog,QStringLiteral("cunit"));
    }
    QVERIFY(rawIds.contains(QStringLiteral("Shared")));
    QVERIFY(rawIds.contains(QStringLiteral("SHARED")));
    QCOMPARE(sources.size(),3);
    for(const auto &node:analysis.nodes) {
        if(node.elementName==QStringLiteral("CEffectDamage")) {
            QVERIFY(node.resolutionIssues.isEmpty());
            continue;
        }
        QVERIFY(node.resolutionIssues.join(QLatin1Char('\n')).contains(QStringLiteral("dependency layer")));
        if(node.id==QStringLiteral("ButtonChild"))
            QVERIFY(node.resolutionIssues.join(QLatin1Char('\n')).contains(QStringLiteral("ButtonParent")));
        for(const auto &value:node.resolvedValues) QVERIFY(!value.known);
    }
    QVERIFY(analysis.dependencySourcesLocated);
    QCOMPARE(analysis.hypotheticalLayerOrder.size(),3);
    QCOMPARE(analysis.hypotheticalLayerOrder[0],analysis.dependencySources[0].sourcePath);
    QCOMPARE(analysis.hypotheticalLayerOrder[1],analysis.dependencySources[1].sourcePath);
    QCOMPARE(analysis.hypotheticalLayerOrder[2],map);
    QVERIFY(!analysis.dependencyGraphComplete);
    QCOMPARE(analysis.completeness,AnalysisCompleteness::Partial);
#endif
}
void CoreTests::missingLocalActorTargetIsNotDeletionProof()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("ActorData.xml")),QByteArrayLiteral("<Catalog><CActor id=\"Root\"><Event>Effect,MissingEffect</Event></CActor></Catalog>")));
    AnalysisResult analysis;QString error;
    QVERIFY(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error));
    for(const auto &candidate:analysis.deepCleanupCandidates)
        if(candidate.kind==DeepCleanupKind::BrokenActorEvent) QVERIFY(candidate.state!=CandidateState::Safe);
}


void CoreTests::galaxyRenameOnlyChangesTypedLiteralSpans()
{
    QTemporaryDir dir;
    const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QString script=QDir(dir.path()).filePath(QStringLiteral("MapScript.galaxy"));
    QVERIFY(writeTextFile(data,QByteArrayLiteral("<Catalog><CUnit id=\"AuditOld\"/><CActorModel id=\"AuditOld\"/></Catalog>")));
    QVERIFY(writeTextFile(script,QByteArrayLiteral("void Audit(){ UnitCreate(1,\"AuditOld\",0,1,Point(0,0),0); StringToText(\"AuditOld\"); /* UnitCreate(1,\"AuditOld\",0,1,Point(0,0),0); */ } // AuditOld\n")));
    AnalysisResult analysis; QString error;
    QVERIFY(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error));
    int unit=-1;for(int i=0;i<analysis.nodes.size();++i)if(analysis.nodes[i].elementName==QStringLiteral("CUnit"))unit=i;
    QVERIFY(unit>=0);RenamePlan plan;plan.valid=true;RenamePlanItem item;item.nodeIndex=unit;item.oldId=QStringLiteral("AuditOld");item.newId=QStringLiteral("AuditNew");item.selected=true;plan.items<<item;
    const auto preview=ReferenceRenamer().preview(analysis,plan);
    QVERIFY2(preview.valid,qPrintable(preview.conflicts.join(QStringLiteral("; "))));
    const auto applied=ReferenceRenamer().apply(analysis,plan,dir.path(),{});
    QVERIFY2(applied.success,qPrintable(applied.error));
    QFile output(script);QVERIFY(output.open(QIODevice::ReadOnly));const auto text=output.readAll();
    QVERIFY(text.contains("UnitCreate(1,\"AuditNew\""));
    QVERIFY(text.contains("StringToText(\"AuditOld\")"));
    QVERIFY(text.contains("/* UnitCreate(1,\"AuditOld\""));
    QVERIFY(text.contains("// AuditOld"));
    QFile xml(data);QVERIFY(xml.open(QIODevice::ReadOnly));const auto bytes=xml.readAll();
    QVERIFY(bytes.contains("CUnit id=\"AuditNew\""));QVERIFY(bytes.contains("CActorModel id=\"AuditOld\""));
}
namespace {
QByteArray auditGuiTriggers()
{
    return QByteArrayLiteral(
        "<?xml version=\"1.0\"?><TriggerData><Standard Id=\"AuditLib\"/>"
        "<Element Type=\"FunctionDef\" Id=\"AuditFunction\"><Parameter Type=\"ParamDef\" Library=\"AuditLib\" Id=\"AuditType\"/></Element>"
        "<Element Type=\"ParamDef\" Id=\"AuditType\"><ParameterType><Type Value=\"gamelink\"/><GameType Value=\"Unit\"/></ParameterType></Element>"
        "<Element Type=\"Param\" Id=\"AuditValue\"><ParameterDef Type=\"ParamDef\" Library=\"AuditLib\" Id=\"AuditType\"/><Value>SharedAudit</Value><ValueType Type=\"gamelink\"/><ValueGameType Type=\"Unit\"/></Element>"
        "<Element Type=\"Param\" Id=\"AuditDisplay\"><Value>SharedAudit</Value><ValueType Type=\"string\"/></Element>"
        "<!-- SharedAudit --></TriggerData>");
}
}
void CoreTests::guiNativeFunctionParameterUsesShippedTypes()
{
    QTemporaryDir dir; QString error; AnalysisResult analysis;
    const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QString triggers=QDir(dir.path()).filePath(QStringLiteral("Triggers"));
    QVERIFY(writeTextFile(data,QByteArrayLiteral("<Catalog><CUnit id=\"NativeAudit\"/><CActorModel id=\"NativeAudit\"/></Catalog>")));
    const QByteArray original=QByteArrayLiteral(
        "<TriggerData><Element Type=\"FunctionCall\" Id=\"Call\"><FunctionDef Type=\"FunctionDef\" Library=\"Ntve\" Id=\"6C39A0DF\"/><Parameter Type=\"Param\" Id=\"Arg\"/></Element>"
        "<Element Type=\"Param\" Id=\"Arg\"><ParameterDef Type=\"ParamDef\" Library=\"Ntve\" Id=\"EF0CF6FF\"/><Value>NativeAudit</Value><ValueType Type=\"gamelink\"/><ValueGameType Type=\"Unit\"/></Element>"
        "<Element Type=\"Param\" Id=\"Label\"><Value>NativeAudit</Value><ValueType Type=\"string\"/></Element><!-- NativeAudit --></TriggerData>");
    QVERIFY(writeTextFile(triggers,original));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    sc2dh::refs::UnifiedReferenceIndex index; index.build(analysis);
    int typed=0;
    for(const auto &record:index.referencesToId(QStringLiteral("NativeAudit")))
        if(record.sourceFile==QStringLiteral("Triggers") && record.strength==sc2dh::refs::ReferenceStrength::Strong) {
            QCOMPARE(record.targetCatalog,QStringLiteral("cunit")); QVERIFY(record.rewritable); ++typed;
        }
    QCOMPARE(typed,1);
    RenamePlan plan;plan.valid=true;
    for(int i=0;i<analysis.nodes.size();++i)if(analysis.nodes[i].elementName==QStringLiteral("CUnit")) {
        RenamePlanItem item;item.nodeIndex=i;item.oldId=QStringLiteral("NativeAudit");item.newId=QStringLiteral("NativeRenamed");item.selected=true;plan.items.append(item);
    }
    const auto result=ReferenceRenamer().apply(analysis,plan,dir.path(),{}); QVERIFY2(result.success,qPrintable(result.error));
    auto expected=original; const int offset=expected.indexOf("<Value>NativeAudit</Value>")+7;
    QVERIFY(offset>=7);expected.replace(offset,QByteArrayLiteral("NativeAudit").size(),"NativeRenamed");
    QFile gui(triggers);QVERIFY(gui.open(QIODevice::ReadOnly));QCOMPARE(gui.readAll(),expected);
    QFile xml(data);QVERIFY(xml.open(QIODevice::ReadOnly));QVERIFY(xml.readAll().contains("CActorModel id=\"NativeAudit\""));
}

void CoreTests::guiNativeConflictingProjectDefinitionRemainsUnknown()
{
    QTemporaryDir dir;QString error;AnalysisResult analysis;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Data.xml")),QByteArrayLiteral("<Catalog><CUnit id=\"NativeAudit\"/><CActorModel id=\"NativeAudit\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Triggers")),QByteArrayLiteral(
        "<TriggerData><Library Id=\"Ntve\"><Element Type=\"ParamDef\" Id=\"EF0CF6FF\"><ParameterType><Type Value=\"gamelink\"/><GameType Value=\"Actor\"/></ParameterType></Element></Library>"
        "<Element Type=\"Param\" Id=\"Arg\"><ParameterDef Type=\"ParamDef\" Library=\"Ntve\" Id=\"EF0CF6FF\"/><Value>NativeAudit</Value><ValueType Type=\"gamelink\"/><ValueGameType Type=\"Unit\"/></Element></TriggerData>")));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    sc2dh::refs::UnifiedReferenceIndex index;index.build(analysis);
    int blocked=0;
    for(const auto &record:index.referencesToId(QStringLiteral("NativeAudit")))if(record.sourceFile==QStringLiteral("Triggers")) {
        QCOMPARE(record.strength,sc2dh::refs::ReferenceStrength::Blocking);QVERIFY(!record.rewritable);++blocked;
    }
    QCOMPARE(blocked,2);
    for(const auto &candidate:analysis.unusedCandidates)QVERIFY(candidate.state!=CandidateState::Safe);
}

void CoreTests::guiNativeBindingChangeRejectsStaleApply()
{
    const auto originalBindings=sc2dh::gui::nativeBindingBytes();
    QVERIFY(sc2dh::gui::nativeBindings()->valid);
    QTemporaryDir dir;QString error;AnalysisResult analysis;
    const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QByteArray original=QByteArrayLiteral("<Catalog><CEffectDamage id=\"UnusedAudit\"/></Catalog>");
    QVERIFY(writeTextFile(data,original));
    FolderAnalyzer analyzer;QVERIFY2(analyzer.analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    const QString resource=QCoreApplication::applicationDirPath()+QStringLiteral("/resources/gui_type_bindings.json");
    struct RestoreResource {
        QString path;QByteArray bytes;bool existed=false;
        ~RestoreResource(){if(existed){QFile f(path);if(f.open(QIODevice::WriteOnly))f.write(bytes);}else QFile::remove(path);}
    } restore{resource,{},QFileInfo::exists(resource)};
    if(restore.existed){QFile f(resource);QVERIFY(f.open(QIODevice::ReadOnly));restore.bytes=f.readAll();}
    QVERIFY(QDir().mkpath(QFileInfo(resource).absolutePath()));
    QVERIFY(writeTextFile(resource,QByteArrayLiteral("{\"formatVersion\":1,\"build\":97563,\"parameters\":{}}")));
    QVERIFY(sc2dh::catalogSchemaFingerprint()!=analysis.catalogSchemaRevision);
    QVERIFY(!sc2dh::gui::nativeBindings()->valid);
    QString backup;QStringList changed;int removed=-1,skipped=-1;
    QVERIFY(!analyzer.applySelectedChanges(analysis,analysis.possibleUnusedNodeIndices,dir.path(),{},&backup,&error,&changed,&removed,&skipped));
    QVERIFY2(error.contains(QStringLiteral("schema"),Qt::CaseInsensitive),qPrintable(error));
    QFile file(data);QVERIFY(file.open(QIODevice::ReadOnly));QCOMPARE(file.readAll(),original);
    // Cache must refresh after the resource is restored, not retain invalid or stale type evidence.
    if(restore.existed)QVERIFY(writeTextFile(resource,restore.bytes));else QVERIFY(QFile::remove(resource));
    QCOMPARE(sc2dh::gui::nativeBindingBytes(),originalBindings);
    QVERIFY(sc2dh::gui::nativeBindings()->valid);
}

void CoreTests::guiLibraryScopedParameterDefinitionsStaySeparate()
{
    QTemporaryDir dir;QString error;AnalysisResult analysis;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Data.xml")),QByteArrayLiteral("<Catalog><CUnit id=\"ScopedAudit\"/><CActorModel id=\"ScopedAudit\"/><CEffectDamage id=\"IndependentAudit\"/></Catalog>")));
    for(const QString library : {QStringLiteral("Units"),QStringLiteral("Actors")}) {
        const QString game=library==QStringLiteral("Units") ? QStringLiteral("Unit") : QStringLiteral("Actor");
        const auto bytes=QStringLiteral("<TriggerData><Standard Id=\"%1\"/><Element Type=\"ParamDef\" Id=\"SharedType\"><ParameterType><Type Value=\"gamelink\"/><GameType Value=\"%2\"/></ParameterType></Element></TriggerData>").arg(library,game).toUtf8();
        QVERIFY(writeTextFile(QDir(dir.path()).filePath(library+QStringLiteral(".SC2Lib")),bytes));
    }
    const QString triggers=QDir(dir.path()).filePath(QStringLiteral("Triggers"));
    const auto original=QByteArrayLiteral("<TriggerData><Element Type=\"Param\" Id=\"U\"><ParameterDef Type=\"ParamDef\" Library=\"Units\" Id=\"SharedType\"/><Value>ScopedAudit</Value></Element><Element Type=\"Param\" Id=\"A\"><ParameterDef Type=\"ParamDef\" Library=\"Actors\" Id=\"SharedType\"/><Value>ScopedAudit</Value></Element></TriggerData>");
    QVERIFY(writeTextFile(triggers,original));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    sc2dh::refs::UnifiedReferenceIndex index;index.build(analysis);
    QSet<QString> domains;
    for(const auto &record:index.referencesToId(QStringLiteral("ScopedAudit")))if(record.sourceFile==QStringLiteral("Triggers")) {
        QCOMPARE(record.strength,sc2dh::refs::ReferenceStrength::Strong);domains.insert(record.targetCatalog);
    }
    QCOMPARE(domains,QSet<QString>({QStringLiteral("cunit"),QStringLiteral("cactor")}));
    for(const auto &candidate:analysis.unusedCandidates)if(analysis.nodes[candidate.nodeIndex].id==QStringLiteral("IndependentAudit"))QCOMPARE(candidate.state,CandidateState::Safe);
    RenamePlan plan;plan.valid=true;
    for(int i=0;i<analysis.nodes.size();++i)if(analysis.nodes[i].elementName==QStringLiteral("CUnit")) {
        RenamePlanItem item;item.nodeIndex=i;item.oldId=QStringLiteral("ScopedAudit");item.newId=QStringLiteral("ScopedRenamed");item.selected=true;plan.items.append(item);
    }
    const auto result=ReferenceRenamer().apply(analysis,plan,dir.path(),{});QVERIFY2(result.success,qPrintable(result.error));
    auto expected=original;const int offset=expected.indexOf("<Value>ScopedAudit</Value>")+7;QVERIFY(offset>=7);
    expected.replace(offset,QByteArrayLiteral("ScopedAudit").size(),"ScopedRenamed");
    QFile file(triggers);QVERIFY(file.open(QIODevice::ReadOnly));QCOMPARE(file.readAll(),expected);
}

void CoreTests::guiCatalogFacingSpecialTypesRemainProtected()
{
    for(const QString kind : {QStringLiteral("catalogentry"),QStringLiteral("abilcmd"),QStringLiteral("soundlink")}) {
        QTemporaryDir dir;QString error;AnalysisResult analysis;
        const QString element=kind==QStringLiteral("abilcmd") ? QStringLiteral("CAbilMove") : kind==QStringLiteral("soundlink") ? QStringLiteral("CSound") : QStringLiteral("CUnit");
        const auto catalog=QStringLiteral("<Catalog><%1 id=\"SpecialAudit\"/><CEffectDamage id=\"IndependentAudit\"/></Catalog>").arg(element).toUtf8();
        QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Data.xml")),catalog));
        const auto gui=QStringLiteral("<TriggerData><Element Type=\"ParamDef\" Id=\"Type\"><ParameterType><Type Value=\"%1\"/></ParameterType></Element><Element Type=\"Param\" Id=\"Arg\"><ParameterDef Type=\"ParamDef\" Id=\"Type\"/><Value>SpecialAudit</Value><ValueType Type=\"%1\"/></Element></TriggerData>").arg(kind).toUtf8();
        QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Triggers")),gui));
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
        int target=-1,independent=-1;
        for(int i=0;i<analysis.nodes.size();++i){if(analysis.nodes[i].id==QStringLiteral("SpecialAudit"))target=i;else if(analysis.nodes[i].id==QStringLiteral("IndependentAudit"))independent=i;}
        QVERIFY(target>=0 && independent>=0);
        QVERIFY2(!analysis.possibleUnusedNodeIndices.contains(target),qPrintable(kind));
        QVERIFY(analysis.possibleUnusedNodeIndices.contains(independent));
        sc2dh::refs::UnifiedReferenceIndex index;index.build(analysis);bool protectedReference=false;
        for(const auto &record:index.referencesToId(QStringLiteral("SpecialAudit")))if(record.sourceFile==QStringLiteral("Triggers")) {
            QCOMPARE(record.strength,sc2dh::refs::ReferenceStrength::Blocking);QVERIFY(!record.rewritable);protectedReference=true;
        }
        QVERIFY(protectedReference);
    }
}

void CoreTests::optimizationCliKeepsOtherCatalogIdentity()
{
    QTemporaryDir dir;QString error;
    const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QString triggers=QDir(dir.path()).filePath(QStringLiteral("Triggers"));
    QVERIFY(writeTextFile(data,QByteArrayLiteral("<Catalog><CUnit id=\"SharedAudit\"/><CActorModel id=\"SharedAudit\"/><CEffectDamage id=\"IndependentAudit\"/></Catalog>")));
    const auto original=auditGuiTriggers();QVERIFY(writeTextFile(triggers,original));
    const QString rules=QDir(dir.path()).filePath(QStringLiteral("rules.json"));
    const QString whitelist=QDir(dir.path()).filePath(QStringLiteral("whitelist.json"));
    const QString report=QDir(dir.path()).filePath(QStringLiteral("result.json"));
    QVERIFY(writeTextFile(rules,QByteArrayLiteral("{}")));QVERIFY(writeTextFile(whitelist,QByteArrayLiteral("[]")));
    const QString cli=QCoreApplication::applicationDirPath()+QStringLiteral("/SC2OptimizeFolder.exe");QVERIFY(QFileInfo::exists(cli));
    QProcess process;process.setWorkingDirectory(dir.path());
    process.start(cli,{dir.path(),rules,whitelist,report,QStringLiteral("--delete-unused")});
    QVERIFY(process.waitForFinished(60000));QCOMPARE(process.exitStatus(),QProcess::NormalExit);
    QVERIFY2(process.exitCode()==0,process.readAllStandardError().constData());
    QFile xml(data);QVERIFY(xml.open(QIODevice::ReadOnly));const auto output=xml.readAll();
    QVERIFY(output.contains("CUnit id=\"SharedAudit\""));QVERIFY(!output.contains("CActorModel"));QVERIFY(!output.contains("IndependentAudit"));
    QFile gui(triggers);QVERIFY(gui.open(QIODevice::ReadOnly));QCOMPARE(gui.readAll(),original);
    QFile result(report);QVERIFY(result.open(QIODevice::ReadOnly));const auto json=QJsonDocument::fromJson(result.readAll()).object();
    QCOMPARE(json.value(QStringLiteral("unusedObjectsRemoved")).toInt(),2);
    QCOMPARE(json.value(QStringLiteral("unusedApplyMode")).toString(),QStringLiteral("applied"));
    const auto keys=json.value(QStringLiteral("unusedObjects")).toArray();QCOMPARE(keys.size(),2);
    for(const auto &value:keys) {
        const auto key=value.toObject();QVERIFY(key.value(QStringLiteral("catalog")).toString()!=QStringLiteral("cunit"));
        QVERIFY(!key.value(QStringLiteral("source")).toString().isEmpty());
    }
}

void CoreTests::optimizationCliReportsNoSafeCandidatesWhenDependencyMissing()
{
    QTemporaryDir dir; QVERIFY(dir.isValid());
    const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QByteArray original=QByteArrayLiteral("<Catalog><CEffectDamage id=\"LocalUnused\"/></Catalog>");
    QVERIFY(writeTextFile(data,original));
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("DocumentInfo")),
        QByteArrayLiteral("<DocInfo><Dependencies><Value>file:Mods/Missing.SC2Mod</Value></Dependencies></DocInfo>")));
    const QString rules=QDir(dir.path()).filePath(QStringLiteral("rules.json"));
    const QString whitelist=QDir(dir.path()).filePath(QStringLiteral("whitelist.json"));
    const QString report=QDir(dir.path()).filePath(QStringLiteral("result.json"));
    QVERIFY(writeTextFile(rules,QByteArrayLiteral("{}")));
    QVERIFY(writeTextFile(whitelist,QByteArrayLiteral("[]")));
    const QString cli=QCoreApplication::applicationDirPath()+QStringLiteral("/SC2OptimizeFolder.exe");
    QVERIFY(QFileInfo::exists(cli));
    QProcess process;
    process.start(cli,{dir.path(),rules,whitelist,report,QStringLiteral("--delete-unused")});
    QVERIFY(process.waitForFinished(60000));
    QCOMPARE(process.exitStatus(),QProcess::NormalExit);
    QVERIFY2(process.exitCode()==0,process.readAllStandardError().constData());
    QFile output(data);QVERIFY(output.open(QIODevice::ReadOnly));QCOMPARE(output.readAll(),original);
    QFile result(report);QVERIFY(result.open(QIODevice::ReadOnly));
    const auto json=QJsonDocument::fromJson(result.readAll()).object();
    QCOMPARE(json.value(QStringLiteral("unusedApplyMode")).toString(),QStringLiteral("no-safe-candidates"));
    QCOMPARE(json.value(QStringLiteral("unusedSafeCandidatesPreviewed")).toInt(),0);
    QCOMPARE(json.value(QStringLiteral("unusedObjectsRemoved")).toInt(),0);
}

void CoreTests::guiGamelinkUsesParamDefinitionCatalog()
{
    QTemporaryDir dir;QString error;AnalysisResult analysis;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Data.xml")),QByteArrayLiteral("<Catalog><CUnit id=\"SharedAudit\"/><CActorModel id=\"SharedAudit\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Triggers")),auditGuiTriggers()));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    sc2dh::refs::UnifiedReferenceIndex index;index.build(analysis);
    int typed=0;
    for(const auto &record:index.referencesToId(QStringLiteral("SharedAudit"))) {
        if(record.sourceFile==QStringLiteral("Triggers") && record.strength==sc2dh::refs::ReferenceStrength::Strong) {
            QCOMPARE(record.targetCatalog,QStringLiteral("cunit"));
            QVERIFY(record.rewritable);++typed;
        }
    }
    QCOMPARE(typed,1);
    for(const auto &candidate:analysis.unusedCandidates) {
        const auto &node=analysis.nodes[candidate.nodeIndex];
        if(node.elementName==QStringLiteral("CActorModel"))QCOMPARE(candidate.state,CandidateState::Safe);
        if(node.elementName==QStringLiteral("CUnit"))QVERIFY(candidate.state!=CandidateState::Safe);
    }
}
void CoreTests::guiMergePreservesDisplayAndComments()
{
    for (const bool batch : {false,true}) {
        QTemporaryDir dir; QString error; AnalysisResult analysis;
        const QString triggers=QDir(dir.path()).filePath(batch ? QStringLiteral("Gui.xml") : QStringLiteral("Triggers"));
        QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Data.xml")),QByteArrayLiteral("<Catalog><CUnit id=\"AuditKeep\"/><CUnit id=\"SharedAudit\"/></Catalog>")));
        auto original=auditGuiTriggers();
        if (batch) {
            original.replace("<Value>SharedAudit</Value>","<Value>Sh&#97;redAudit</Value>");
            original.replace("SharedAudit", "UnrelatedAudit");
        }
        QVERIFY(writeTextFile(triggers,original));
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
        int keep=-1,remove=-1;
        for(int i=0;i<analysis.nodes.size();++i) {
            if(analysis.nodes[i].id==QStringLiteral("AuditKeep"))keep=i;
            if(analysis.nodes[i].id==QStringLiteral("SharedAudit"))remove=i;
        }
        QVERIFY(keep>=0 && remove>=0);
        const MergeRequest request{keep,{remove}};
        const auto result=batch ? MergeService().applyBatch(analysis,{request},dir.path(),{})
                                : MergeService().apply(analysis,request,dir.path(),{});
        QVERIFY2(result.success,qPrintable(result.error));
        QFile file(triggers); QVERIFY(file.open(QIODevice::ReadOnly));
        auto expected=original;
        const QByteArray carrier=batch ? QByteArray("Sh&#97;redAudit") : QByteArray("SharedAudit");
        const int offset=expected.indexOf("<Value>"+carrier+"</Value>")+7;
        QVERIFY(offset>=7); expected.replace(offset,carrier.size(),"AuditKeep");
        QCOMPARE(file.readAll(),expected);
    }
}

void CoreTests::mergeTypedConsumersUseCatalogWhenIdsOverlap()
{
    for (const bool batch : {false,true}) {
        QTemporaryDir dir; QString error; AnalysisResult analysis;
        const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
        const QString triggers=QDir(dir.path()).filePath(QStringLiteral("Triggers"));
        const QString script=QDir(dir.path()).filePath(QStringLiteral("Test.galaxy"));
        QVERIFY(writeTextFile(data,QByteArrayLiteral("<Catalog><CUnit id=\"AuditKeep\"/><CUnit id=\"SharedAudit\"/><CActorModel id=\"SharedAudit\"/></Catalog>")));
        const auto gui=auditGuiTriggers(); QVERIFY(writeTextFile(triggers,gui));
        const QByteArray galaxy=QByteArrayLiteral("void Test(){UnitCreate(1,\"SharedAudit\",0,1,Point(0,0),0); CatalogFieldValueGet(c_gameCatalogActor,\"SharedAudit\",\"Name\",0); StringToText(\"SharedAudit\");} // SharedAudit\n");
        QVERIFY(writeTextFile(script,galaxy));
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
        int keep=-1,remove=-1;
        for(int i=0;i<analysis.nodes.size();++i) {
            if(analysis.nodes[i].id==QStringLiteral("AuditKeep"))keep=i;
            if(analysis.nodes[i].id==QStringLiteral("SharedAudit") && analysis.nodes[i].elementName==QStringLiteral("CUnit"))remove=i;
        }
        QVERIFY(keep>=0 && remove>=0); const MergeRequest request{keep,{remove}};
        const auto preview=MergeService().preview(analysis,request); QVERIFY2(preview.valid,qPrintable(preview.warnings.join('\n')));
        const auto result=batch ? MergeService().applyBatch(analysis,{request},dir.path(),{})
                                : MergeService().apply(analysis,request,dir.path(),{});
        QVERIFY2(result.success,qPrintable(result.error)); QCOMPARE(result.nodesDeleted,1);
        auto expectedGui=gui; const int offset=expectedGui.indexOf("<Value>SharedAudit</Value>")+7;
        QVERIFY(offset>=7); expectedGui.replace(offset,11,"AuditKeep");
        QFile guiFile(triggers); QVERIFY(guiFile.open(QIODevice::ReadOnly)); QCOMPARE(guiFile.readAll(),expectedGui);
        auto expectedGalaxy=galaxy; expectedGalaxy.replace(expectedGalaxy.indexOf("SharedAudit"),11,"AuditKeep");
        QFile galaxyFile(script); QVERIFY(galaxyFile.open(QIODevice::ReadOnly)); QCOMPARE(galaxyFile.readAll(),expectedGalaxy);
        QFile xml(data); QVERIFY(xml.open(QIODevice::ReadOnly)); const auto output=xml.readAll();
        QVERIFY(output.contains("CActorModel id=\"SharedAudit\"")); QVERIFY(!output.contains("CUnit id=\"SharedAudit\""));
    }
}

void CoreTests::mergeXmlReferencesUseTargetCatalog()
{
    for (const bool batch : {false,true}) {
        QTemporaryDir dir; QString error; AnalysisResult analysis;
        const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
        const QByteArray catalog=QByteArrayLiteral("<Catalog><CUnit id=\"AuditKeep\"/><CUnit id=\"SharedAudit\"/><CActorModel id=\"SharedAudit\"/><CActorModel id=\"AuditChild\" parent=\"SharedAudit\"/><CEffectCreateUnit id=\"AuditSpawn\"><SpawnUnit value=\"SharedAudit\"/></CEffectCreateUnit><CActorUnit id=\"AuditBinding\"><On Terms=\"UnitBirth.SharedAudit\" Send=\"Create\"/></CActorUnit></Catalog>");
        QVERIFY(writeTextFile(data,catalog));
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
        int keep=-1,remove=-1;
        for(int i=0;i<analysis.nodes.size();++i) {
            if(analysis.nodes[i].id==QStringLiteral("AuditKeep"))keep=i;
            if(analysis.nodes[i].id==QStringLiteral("SharedAudit") && analysis.nodes[i].elementName==QStringLiteral("CUnit"))remove=i;
        }
        QVERIFY(keep>=0 && remove>=0); const MergeRequest request{keep,{remove}};
        const auto preview=MergeService().preview(analysis,request); QVERIFY2(preview.valid,qPrintable(preview.warnings.join('\n')));
        const auto result=batch ? MergeService().applyBatch(analysis,{request},dir.path(),{})
                                : MergeService().apply(analysis,request,dir.path(),{});
        QVERIFY2(result.success,qPrintable(result.error));
        QFile xml(data); QVERIFY(xml.open(QIODevice::ReadOnly)); pugi::xml_document doc;
        const auto bytes=xml.readAll(); QVERIFY(doc.load_buffer(bytes.constData(),size_t(bytes.size())));
        QCOMPARE(QString::fromUtf8(doc.select_node("/Catalog/CActorModel[@id='AuditChild']").node().attribute("parent").value()),QStringLiteral("SharedAudit"));
        QCOMPARE(QString::fromUtf8(doc.select_node("/Catalog/CEffectCreateUnit/SpawnUnit").node().attribute("value").value()),QStringLiteral("AuditKeep"));
        QCOMPARE(QString::fromUtf8(doc.select_node("/Catalog/CActorUnit/On").node().attribute("Terms").value()),QStringLiteral("UnitBirth.AuditKeep"));
        QVERIFY(doc.select_node("/Catalog/CActorModel[@id='SharedAudit']"));
        QVERIFY(!doc.select_node("/Catalog/CUnit[@id='SharedAudit']"));
    }
}

void CoreTests::mergeVerifierFindsDanglingTypedConsumersWithoutTarget()
{
    for (const bool gui : {false,true}) for (const bool retainedActor : {false,true}) {
        QTemporaryDir dir; QString error; AnalysisResult analysis;
        const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
        QVERIFY(writeTextFile(data,retainedActor ? QByteArrayLiteral("<Catalog><CActorModel id=\"SharedAudit\"/></Catalog>") : QByteArrayLiteral("<Catalog/>")));
        const QString source=QDir(dir.path()).filePath(gui ? QStringLiteral("Triggers") : QStringLiteral("Test.galaxy"));
        QVERIFY(writeTextFile(source,gui ? auditGuiTriggers() : QByteArrayLiteral("void Test(){UnitCreate(1,\"SharedAudit\",0,1,Point(0,0),0);}")));
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
        const QHash<QString,QSet<QString>> removed{{QStringLiteral("SharedAudit"),{QStringLiteral("cunit")}}};
        QString auditError;
        QVERIFY(!MergeService::verifyRemovedReferences(analysis,removed,&auditError));
        QVERIFY(auditError.contains(QStringLiteral("SharedAudit")));
        QVERIFY(auditError.contains(gui ? QStringLiteral("Triggers") : QStringLiteral("Test.galaxy")));
        // An established Actor reference does not point at the removed Unit.
        auto valid=gui ? auditGuiTriggers() : QByteArrayLiteral("void Test(){CatalogFieldValueGet(c_gameCatalogActor,\"SharedAudit\",\"Name\",0); StringToText(\"SharedAudit\");}");
        if(gui) {valid.replace("Type=\"Unit\"","Type=\"Actor\""); valid.replace("Value=\"Unit\"","Value=\"Actor\"");}
        QVERIFY(writeTextFile(source,valid));
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
        QVERIFY2(MergeService::verifyRemovedReferences(analysis,removed,&auditError),qPrintable(auditError));
    }
}

void CoreTests::mergeVerifierReadsObjectsWithoutRemovedTarget()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QString objects=QDir(dir.path()).filePath(QStringLiteral("Objects"));
    QVERIFY(writeTextFile(data,QByteArrayLiteral("<Catalog><CActorModel id=\"SharedAudit\"/></Catalog>")));
    const QHash<QString,QSet<QString>> removed{{QStringLiteral("SharedAudit"),{QStringLiteral("cunit")}}};
    const auto check=[&](const QByteArray &source,bool shouldPass) {
        if(!writeTextFile(objects,source)) return false;
        AnalysisResult rebuilt;
        QString error;
        if(!FolderAnalyzer().analyzeFolder(dir.path(),{},&rebuilt,&error)) return false;
        const bool passed=MergeService::verifyRemovedReferences(rebuilt,removed,&error);
        return passed==shouldPass && (passed || error.contains(QStringLiteral("Objects")));
    };
    QVERIFY(check(QByteArrayLiteral("ObjectUnit { Type=\"SharedAudit\" }\n"),false));
    QVERIFY(check(QByteArrayLiteral("// SharedAudit\nObjectDoodad { Type=\"SharedAudit\" }\n"),true));
    QVERIFY(check(QByteArrayLiteral("ObjectDoodad { Name=\"SharedAudit\" }\n"),false));
    const QString utf16=QStringLiteral("ObjectUnit { Type=\"SharedAudit\" }\n");
    const QByteArray utf16Bytes(reinterpret_cast<const char *>(utf16.utf16()),utf16.size()*2);
    QVERIFY(check(utf16Bytes,false));
}

void CoreTests::mergeAmbiguousUnscopedConsumerBlocksRemoval()
{
    for (const bool batch : {false,true}) {
        QTemporaryDir dir; QString error; AnalysisResult analysis;
        const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
        const QString source=QDir(dir.path()).filePath(QStringLiteral("MapScript.txt"));
        const QByteArray catalog=QByteArrayLiteral("<Catalog><CUnit id=\"AuditKeep\"/><CUnit id=\"SharedAudit\"/><CActorModel id=\"SharedAudit\"/></Catalog>");
        const QByteArray consumer=QByteArrayLiteral("UnknownConsumer SharedAudit\n");
        QVERIFY(writeTextFile(data,catalog)); QVERIFY(writeTextFile(source,consumer));
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
        int keep=-1,remove=-1;
        for(int i=0;i<analysis.nodes.size();++i) {
            if(analysis.nodes[i].id==QStringLiteral("AuditKeep"))keep=i;
            if(analysis.nodes[i].id==QStringLiteral("SharedAudit") && analysis.nodes[i].elementName==QStringLiteral("CUnit"))remove=i;
        }
        QVERIFY(keep>=0 && remove>=0);
        sc2dh::refs::UnifiedReferenceIndex index; index.build(analysis); bool unscoped=false;
        for(const auto &reference:index.strongReferencesToId(QStringLiteral("SharedAudit")))
            unscoped |= reference.sourceFile==QStringLiteral("MapScript.txt") && reference.targetCatalog.isEmpty();
        QVERIFY(unscoped);
        const MergeRequest request{keep,{remove}}; QVERIFY(!MergeService().preview(analysis,request).valid);
        const auto result=batch ? MergeService().applyBatch(analysis,{request},dir.path(),{})
                                : MergeService().apply(analysis,request,dir.path(),{});
        QVERIFY(!result.success || (result.nodesDeleted==0 && result.skippedMerges>0));
        QFile xml(data); QVERIFY(xml.open(QIODevice::ReadOnly)); QCOMPARE(xml.readAll(),catalog);
        QFile text(source); QVERIFY(text.open(QIODevice::ReadOnly)); QCOMPARE(text.readAll(),consumer);
    }
}

void CoreTests::xmlUnknownCarriersBlockOnlyAffectedTargets()
{
    QTemporaryDir dir; QString error; AnalysisResult analysis;
    const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QByteArray catalog=QByteArrayLiteral("<Catalog><CEffectDamage id=\"AuditKeep\"><Amount value=\"5\"/></CEffectDamage><CEffectDamage id=\"AuditOld\"><Amount value=\"5\"/></CEffectDamage><CEffectDamage id=\"IndependentEffect\"><Amount value=\"7\"/></CEffectDamage><CUnit id=\"Consumer\" CustomInfo=\"AuditOld\"><ModelDecoration value=\"AuditOld\"/><ExtensionNote>AuditOld</ExtensionNote><UnknownNode id=\"AuditOld\" parent=\"AuditOld\"/></CUnit></Catalog>");
    QVERIFY(writeTextFile(data,catalog));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    int keep=-1,old=-1; bool independentSafe=false,oldUnknown=false;
    for(int i=0;i<analysis.nodes.size();++i) {
        if(analysis.nodes[i].id==QStringLiteral("AuditKeep"))keep=i;
        if(analysis.nodes[i].id==QStringLiteral("AuditOld"))old=i;
    }
    QVERIFY(keep>=0 && old>=0);
    for(const auto &candidate:analysis.unusedCandidates) {
        if(candidate.nodeIndex==old) oldUnknown=candidate.removalSafety==RemovalSafety::Unknown;
        if(analysis.nodes[candidate.nodeIndex].id==QStringLiteral("IndependentEffect")) independentSafe=candidate.state==CandidateState::Safe;
    }
    QVERIFY(oldUnknown); QVERIFY(independentSafe);
    sc2dh::refs::UnifiedReferenceIndex index; index.build(analysis); int blocked=0; bool nestedId=false, nestedParent=false;
    for(const auto &reference:index.referencesToId(QStringLiteral("AuditOld")))
        if(reference.strength==sc2dh::refs::ReferenceStrength::Blocking && reference.detail.contains(QStringLiteral("XML"))) {++blocked; nestedId |= reference.fieldPath.endsWith(QStringLiteral("/@id")); nestedParent |= reference.fieldPath.endsWith(QStringLiteral("/@parent"));}
    QVERIFY(blocked>=5); QVERIFY(nestedId); QVERIFY(nestedParent);
    const MergeRequest request{keep,{old}};
    QVERIFY(!MergeService().preview(analysis,request).valid);
    QVERIFY(!MergeService().apply(analysis,request,dir.path(),{}).success);
    const auto batch=MergeService().applyBatch(analysis,{request},dir.path(),{});
    QVERIFY(!batch.success || (batch.nodesDeleted==0 && batch.skippedMerges>0));
    RenamePlan plan; plan.valid=true; RenamePlanItem item; item.nodeIndex=old; item.oldId=QStringLiteral("AuditOld");item.newId=QStringLiteral("AuditNew");item.selected=true;plan.items<<item;
    QVERIFY(!ReferenceRenamer().preview(analysis,plan).valid);
    QVERIFY(!ReferenceRenamer().apply(analysis,plan,dir.path(),{}).success);
    QFile xml(data); QVERIFY(xml.open(QIODevice::ReadOnly)); QCOMPARE(xml.readAll(),catalog);
}

void CoreTests::caseVariantTypedReferenceRejectsMutation()
{
    QTemporaryDir dir; QString error; AnalysisResult analysis;
    const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QByteArray source=QByteArrayLiteral("<Catalog><CUnit id=\"AuditKeep\"/><CUnit id=\"AuditOld\"/><CEffectCreateUnit id=\"Spawn\"><SpawnUnit value=\"auditold\"/></CEffectCreateUnit></Catalog>");
    QVERIFY(writeTextFile(data,source));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    int old=-1,keep=-1;
    for(int i=0;i<analysis.nodes.size();++i){
        if(analysis.nodes[i].id==QStringLiteral("AuditOld"))old=i;
        if(analysis.nodes[i].id==QStringLiteral("AuditKeep"))keep=i;
    }
    QVERIFY(old>=0 && keep>=0);
    sc2dh::refs::UnifiedReferenceIndex index; index.build(analysis);
    bool variant=false;
    for(const auto &record:index.strongReferencesToId(QStringLiteral("AuditOld")))
        variant |= record.targetId==QStringLiteral("auditold");
    QVERIFY(variant);
    RenamePlan plan; plan.valid=true; RenamePlanItem item; item.nodeIndex=old;item.oldId=QStringLiteral("AuditOld");item.newId=QStringLiteral("AuditNew");item.selected=true;plan.items<<item;
    QVERIFY(!ReferenceRenamer().preview(analysis,plan).valid);
    QVERIFY(!ReferenceRenamer().apply(analysis,plan,dir.path(),{}).success);
    const MergeRequest request{keep,{old}};
    QVERIFY(!MergeService().preview(analysis,request).valid);
    const auto batch=MergeService().applyBatch(analysis,{request},dir.path(),{});
    QVERIFY(!batch.success || (batch.nodesDeleted==0 && batch.skippedMerges>0));
    QFile xml(data);QVERIFY(xml.open(QIODevice::ReadOnly));QCOMPARE(xml.readAll(),source);
}

void CoreTests::caseVariantGalaxyReferenceRejectsMutation()
{
    QTemporaryDir dir; QString error; AnalysisResult analysis;
    const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QString script=QDir(dir.path()).filePath(QStringLiteral("MapScript.galaxy"));
    const QByteArray source=QByteArrayLiteral("<Catalog><CUnit id=\"AuditKeep\"/><CUnit id=\"AuditOld\"/></Catalog>");
    const QByteArray galaxy=QByteArrayLiteral("void Test(){UnitCreate(1,\"auditold\",0,1,Point(0,0),0);}");
    QVERIFY(writeTextFile(data,source)); QVERIFY(writeTextFile(script,galaxy));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    int old=-1,keep=-1;
    for(int i=0;i<analysis.nodes.size();++i){
        if(analysis.nodes[i].id==QStringLiteral("AuditOld"))old=i;
        if(analysis.nodes[i].id==QStringLiteral("AuditKeep"))keep=i;
    }
    QVERIFY(old>=0 && keep>=0);
    sc2dh::refs::UnifiedReferenceIndex index;index.build(analysis);
    bool variant=false;
    for(const auto &record:index.strongReferencesToId(QStringLiteral("AuditOld")))
        variant |= record.sourceToken==QStringLiteral("auditold")
            && record.targetCatalog==QStringLiteral("cunit");
    QVERIFY(variant);
    RenamePlan plan;plan.valid=true;RenamePlanItem item;item.nodeIndex=old;item.oldId=QStringLiteral("AuditOld");item.newId=QStringLiteral("AuditNew");item.selected=true;plan.items<<item;
    QVERIFY(!ReferenceRenamer().preview(analysis,plan).valid);
    QVERIFY(!ReferenceRenamer().apply(analysis,plan,dir.path(),{}).success);
    const MergeRequest request{keep,{old}};
    QVERIFY(!MergeService().preview(analysis,request).valid);
    QFile xml(data);QVERIFY(xml.open(QIODevice::ReadOnly));QCOMPARE(xml.readAll(),source);
    QFile text(script);QVERIFY(text.open(QIODevice::ReadOnly));QCOMPARE(text.readAll(),galaxy);
}

void CoreTests::removedReferenceVerifierReadsUnknownXmlWithoutTarget()
{
    QTemporaryDir dir;QString error;AnalysisResult analysis;
    const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QByteArray source=QByteArrayLiteral("<Catalog><CUnit id=\"Watcher\" CustomInfo=\"AuditOld\"/><CModel id=\"Unrelated\"><Model value=\"Assets/AuditOld.m3\"/></CModel></Catalog>");
    QVERIFY(writeTextFile(data,source));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    const QHash<QString,QSet<QString>> removed{{QStringLiteral("AuditOld"),{QStringLiteral("cunit")}}};
    QVERIFY(!MergeService::verifyRemovedReferences(analysis,removed,&error));
    QVERIFY(error.contains(QStringLiteral("AuditOld")));
    QFile xml(data);QVERIFY(xml.open(QIODevice::ReadOnly));QCOMPARE(xml.readAll(),source);
    xml.close();
    const QByteArray assetOnly=QByteArrayLiteral("<Catalog><CModel id=\"Unrelated\"><Model value=\"Assets/AuditOld.m3\"/></CModel></Catalog>");
    QVERIFY(writeTextFile(data,assetOnly));
    AnalysisResult independent;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&independent,&error),qPrintable(error));
    error.clear();
    QVERIFY2(MergeService::verifyRemovedReferences(independent,removed,&error),qPrintable(error));
}

void CoreTests::xmlTypedCarrierRewritesWithUnknownNeighbor()
{
    for(const bool rename : {false,true}) {
        QTemporaryDir dir; QString error; AnalysisResult analysis;
        const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
        const QByteArray source=QByteArrayLiteral("<Catalog><?token id=\"unrelated\" value=\"Keep\"?><CUnit id=\"AuditOld\"/><CUnit id=\"AuditKeep\"/><CEffectCreateUnit id=\"Spawn\"><SpawnUnit value=\"AuditOld\"/><UnknownBadge value=\"Stay &amp; Play\"/><!--AuditOld--></CEffectCreateUnit></Catalog>");
        QVERIFY(writeTextFile(data,source));
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
        int old=-1,keep=-1;
        for(int i=0;i<analysis.nodes.size();++i){
            if(analysis.nodes[i].id==QStringLiteral("AuditOld"))old=i;
            if(analysis.nodes[i].id==QStringLiteral("AuditKeep"))keep=i;
        }
        QVERIFY(old>=0 && keep>=0);
        if(rename) {
            RenamePlan plan; plan.valid=true; RenamePlanItem item; item.nodeIndex=old;item.oldId=QStringLiteral("AuditOld");item.newId=QStringLiteral("AuditNew");item.selected=true;plan.items<<item;
            const auto result=ReferenceRenamer().apply(analysis,plan,dir.path(),{});
            QVERIFY2(result.success,qPrintable(result.error));
        } else {
            const auto result=MergeService().apply(analysis,MergeRequest{keep,{old}},dir.path(),{});
            QVERIFY2(result.success,qPrintable(result.error));
        }
        QFile xml(data); QVERIFY(xml.open(QIODevice::ReadOnly)); const QByteArray output=xml.readAll();
        QVERIFY(output.contains("<?token id=\"unrelated\" value=\"Keep\"?>"));
        QVERIFY(output.contains("UnknownBadge value=\"Stay &amp; Play\""));
        QVERIFY(output.contains("<!--AuditOld-->"));
        pugi::xml_document doc; QVERIFY(doc.load_buffer(output.constData(),size_t(output.size()),sc2dh::xmlParseFlags));
        const QString expected=rename ? QStringLiteral("AuditNew") : QStringLiteral("AuditKeep");
        QCOMPARE(QString::fromUtf8(doc.select_node("/Catalog/CEffectCreateUnit/SpawnUnit").node().attribute("value").value()),expected);
        QVERIFY(!doc.select_node("/Catalog/CUnit[@id='AuditOld']"));
        if(rename) QVERIFY(doc.select_node("/Catalog/CUnit[@id='AuditKeep']"));
    }
}

void CoreTests::xmlKnownAssetPathDoesNotFollowCatalogRename()
{
    QTemporaryDir dir; QString error; AnalysisResult analysis;
    const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QByteArray original=QByteArrayLiteral("<Catalog><CModel id=\"SharedAudit\"><Model value=\"Assets/SharedAudit.m3\"/></CModel></Catalog>");
    QVERIFY(writeTextFile(data,original));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    int target=-1;
    for(int i=0;i<analysis.nodes.size();++i) if(analysis.nodes[i].id==QStringLiteral("SharedAudit"))target=i;
    QVERIFY(target>=0);
    RenamePlan plan;plan.valid=true;RenamePlanItem item;item.nodeIndex=target;item.oldId=QStringLiteral("SharedAudit");item.newId=QStringLiteral("RenamedAudit");item.selected=true;plan.items<<item;
    const auto result=ReferenceRenamer().apply(analysis,plan,dir.path(),{});
    QVERIFY2(result.success,qPrintable(result.error));
    QFile xml(data);QVERIFY(xml.open(QIODevice::ReadOnly));const auto output=xml.readAll();
    QVERIFY(output.contains("CModel id=\"RenamedAudit\""));
    QVERIFY(output.contains("Model value=\"Assets/SharedAudit.m3\""));
    QVERIFY(!output.contains("Assets/RenamedAudit.m3"));
}

void CoreTests::guiUnresolvedTypeBlocksRename()
{
    for (const bool conflicting : {false,true}) {
        QTemporaryDir dir; QString error; AnalysisResult analysis;
        const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
        const QString triggers=QDir(dir.path()).filePath(QStringLiteral("Triggers"));
        const QByteArray catalog=QByteArrayLiteral("<Catalog><CUnit id=\"SharedAudit\"/><CActorModel id=\"SharedAudit\"/></Catalog>");
        QVERIFY(writeTextFile(data,catalog));
        auto original=auditGuiTriggers();
        if(conflicting) original.replace("<ValueGameType Type=\"Unit\"/>","<ValueGameType Type=\"Actor\"/>");
        else original.replace("Id=\"AuditType\"/><Value>","Id=\"MissingType\"/><Value>");
        QVERIFY(writeTextFile(triggers,original));
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
        sc2dh::refs::UnifiedReferenceIndex index; index.build(analysis);
        bool blocked=false;
        for(const auto &record:index.referencesToId(QStringLiteral("SharedAudit")))
            if(record.sourceFile==QStringLiteral("Triggers") && record.targetCatalog==QStringLiteral("cunit")) {
                QCOMPARE(record.strength,sc2dh::refs::ReferenceStrength::Blocking);
                QVERIFY(!record.rewritable); blocked=true;
            }
        QVERIFY(blocked);
        for(const auto &candidate:analysis.unusedCandidates)
            if(!conflicting && analysis.nodes[candidate.nodeIndex].elementName==QStringLiteral("CActorModel"))
                QCOMPARE(candidate.state,CandidateState::Safe);
        RenamePlan plan; plan.valid=true;
        for(int i=0;i<analysis.nodes.size();++i)if(analysis.nodes[i].elementName==QStringLiteral("CUnit")) {
            RenamePlanItem item; item.nodeIndex=i; item.oldId=QStringLiteral("SharedAudit");
            item.newId=QStringLiteral("RenamedAudit"); item.selected=true; plan.items.append(item);
        }
        const auto result=ReferenceRenamer().apply(analysis,plan,dir.path(),{});
        QVERIFY(!result.success);
        QFile xml(data); QVERIFY(xml.open(QIODevice::ReadOnly)); QCOMPARE(xml.readAll(),catalog);
        QFile gui(triggers); QVERIFY(gui.open(QIODevice::ReadOnly)); QCOMPARE(gui.readAll(),original);
    }
}

void CoreTests::guiUnresolvedTypeBlocksMerge()
{
    for(const bool batch : {false,true}) {
        QTemporaryDir dir; QString error; AnalysisResult analysis;
        const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
        const QString triggers=QDir(dir.path()).filePath(QStringLiteral("Triggers"));
        const QByteArray catalog=QByteArrayLiteral("<Catalog><CUnit id=\"AuditKeep\"/><CUnit id=\"SharedAudit\"/></Catalog>");
        QVERIFY(writeTextFile(data,catalog));
        auto original=auditGuiTriggers(); original.replace("Id=\"AuditType\"/><Value>","Id=\"MissingType\"/><Value>");
        QVERIFY(writeTextFile(triggers,original));
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
        int keep=-1,remove=-1;
        for(int i=0;i<analysis.nodes.size();++i) {
            if(analysis.nodes[i].id==QStringLiteral("AuditKeep"))keep=i;
            if(analysis.nodes[i].id==QStringLiteral("SharedAudit"))remove=i;
        }
        QVERIFY(keep>=0 && remove>=0);
        const MergeRequest request{keep,{remove}};
        const auto preview=MergeService().preview(analysis,request); QVERIFY(!preview.valid);
        const auto result=batch ? MergeService().applyBatch(analysis,{request},dir.path(),{})
                                : MergeService().apply(analysis,request,dir.path(),{});
        QVERIFY(!result.success || (result.nodesDeleted==0 && result.skippedMerges>0));
        QFile xml(data); QVERIFY(xml.open(QIODevice::ReadOnly)); QCOMPARE(xml.readAll(),catalog);
        QFile gui(triggers); QVERIFY(gui.open(QIODevice::ReadOnly)); QCOMPARE(gui.readAll(),original);
    }
}

void CoreTests::guiRenameOnlyChangesEstablishedGamelinkValues()
{
    QTemporaryDir dir;QString error;AnalysisResult analysis;
    const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QString triggers=QDir(dir.path()).filePath(QStringLiteral("Triggers"));
    QVERIFY(writeTextFile(data,QByteArrayLiteral("<Catalog><CUnit id=\"SharedAudit\"/><CActorModel id=\"SharedAudit\"/></Catalog>")));
    auto original=auditGuiTriggers();
    original.replace("<Value>SharedAudit</Value>", "<Value>Sh&#97;redAudit</Value>");
    original.replace("SharedAudit", "DisplayAudit");
    QVERIFY(writeTextFile(triggers,original));
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    RenamePlan plan;plan.valid=true;
    for(int i=0;i<analysis.nodes.size();++i)if(analysis.nodes[i].elementName==QStringLiteral("CUnit")) {
        RenamePlanItem item;item.nodeIndex=i;item.oldId=QStringLiteral("SharedAudit");item.newId=QStringLiteral("RenamedAudit");item.selected=true;plan.items.append(item);
    }
    const auto result=ReferenceRenamer().apply(analysis,plan,dir.path(),{});
    QVERIFY2(result.success,qPrintable(result.error));
    QFile file(triggers);QVERIFY(file.open(QIODevice::ReadOnly));
    auto expected=original;const int offset=expected.indexOf("<Value>Sh&#97;redAudit</Value>")+7;
    QVERIFY(offset>=7);expected.replace(offset,QByteArrayLiteral("Sh&#97;redAudit").size(),"RenamedAudit");
    QCOMPARE(file.readAll(),expected);
    QFile xml(data);QVERIFY(xml.open(QIODevice::ReadOnly));
    QVERIFY(xml.readAll().contains("CActorModel id=\"SharedAudit\""));
}

void CoreTests::galaxyShadowedConstantRemainsUnknown()
{
    const auto result=sc2dh::galaxy::scan(QStringLiteral("const string Kind=\"AuditA\"; void Test(string Kind){ UnitCreate(1,Kind,0,1,Point(0,0),0); }"));
    QCOMPARE(result.references.size(),1);
    QVERIFY(result.references[0].value.isEmpty());
    QVERIFY(!result.references[0].rewritable);
    const auto cycle=sc2dh::galaxy::scan(QStringLiteral("const string A=B; const string B=A; void Test(){ UnitCreate(1,A,0,1,Point(0,0),0); }"));
    QCOMPARE(cycle.references.size(),1);
    QVERIFY(cycle.references[0].value.isEmpty());
    QString expanding=QStringLiteral("const string C0=\"A\";");
    for(int i=1;i<=13;++i) expanding+=QStringLiteral("const string C%1=C%2+C%2;").arg(i).arg(i-1);
    expanding+=QStringLiteral("void Test(){UnitCreate(1,C13,0,1,Point(0,0),0);}");
    const auto bounded=sc2dh::galaxy::scan(expanding);
    QCOMPARE(bounded.references.size(),1);
    QVERIFY(bounded.references[0].value.isEmpty());
    const QString nested=QStringLiteral("void Test(){UnitCreate(1,")+QString(64,QLatin1Char('('))+QStringLiteral("\"AuditA\"")+QString(64,QLatin1Char(')'))+QStringLiteral(",0,1,Point(0,0),0);}");
    const auto depthLimited=sc2dh::galaxy::scan(nested);
    QCOMPARE(depthLimited.references.size(),1);
    QVERIFY(depthLimited.references[0].value.isEmpty());
    const auto broken=sc2dh::galaxy::scan(QStringLiteral("void Test(){UnitCreate(1,\"AuditA\",0 /* unfinished"));
    QVERIFY(!broken.complete);
    QVERIFY(!sc2dh::galaxy::scan(QStringLiteral("void Test(){ UnitCreate(1,\"AuditA\"); }")).complete);
    QVERIFY(!sc2dh::galaxy::scan(QStringLiteral("text StringToText(string value){return null;} void Test(){StringToText(\"AuditA\");}")).complete);
}

void CoreTests::galaxyMergePreservesDisplayAndComments()
{
    QTemporaryDir dir;
    const QString data = QDir(dir.path()).absoluteFilePath(QStringLiteral("Data.xml"));
    const QString script = QDir(dir.path()).absoluteFilePath(QStringLiteral("Test.galaxy"));
    QVERIFY(writeTextFile(data, QByteArrayLiteral("<Catalog><CEffectDamage id=\"AuditKeep\"><Amount value=\"5\"/></CEffectDamage><CEffectDamage id=\"AuditRemove\"><Amount value=\"5\"/></CEffectDamage></Catalog>")));
    const QByteArray source = QByteArrayLiteral("void Test(){ CatalogFieldValueGet(c_gameCatalogEffect, \"AuditRemove\", \"Amount\", 0); StringToText(\"AuditRemove\"); /* CatalogFieldValueGet(c_gameCatalogEffect, \"AuditRemove\", \"Amount\", 0); */ }\n// AuditRemove\n");
    QVERIFY(writeTextFile(script, source));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    int keep=-1, remove=-1;
    for(int i=0;i<analysis.nodes.size();++i) {
        if(analysis.nodes[i].id==QStringLiteral("AuditKeep"))keep=i;
        if(analysis.nodes[i].id==QStringLiteral("AuditRemove"))remove=i;
    }
    QVERIFY(keep>=0 && remove>=0);
    const auto result=MergeService().apply(analysis, MergeRequest{keep,{remove}}, dir.path(), {});
    QVERIFY2(result.success,qPrintable(result.error));
    QFile file(script); QVERIFY(file.open(QIODevice::ReadOnly));
    QByteArray expected=source;
    const int start=expected.indexOf("AuditRemove");
    expected.replace(start, QByteArrayLiteral("AuditRemove").size(), "AuditKeep");
    QCOMPARE(file.readAll(),expected);
}

void CoreTests::galaxyUnresolvedReferencesBlockMerge()
{
    const QList<QByteArray> scripts{
        QByteArrayLiteral("const string Kind=\"Audit\"+\"Remove\"; void Test(){UnitCreate(1,Kind,0,1,Point(0,0),0);}"),
        QByteArrayLiteral("void Test(string Kind){UnitCreate(1,Kind,0,1,Point(0,0),0);}"),
        QByteArrayLiteral("void Test(){UnknownConsumer(\"AuditRemove\");}")
    };
    for (const auto &source : scripts) for (const bool batch : {false,true}) {
        QTemporaryDir dir; QString error; AnalysisResult analysis;
        const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
        const QString script=QDir(dir.path()).filePath(QStringLiteral("Test.galaxy"));
        const QByteArray catalog=QByteArrayLiteral("<Catalog><CUnit id=\"AuditKeep\"/><CUnit id=\"AuditRemove\"/></Catalog>");
        QVERIFY(writeTextFile(data,catalog)); QVERIFY(writeTextFile(script,source));
        QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
        int keep=-1,remove=-1;
        for(int i=0;i<analysis.nodes.size();++i) {
            if(analysis.nodes[i].id==QStringLiteral("AuditKeep"))keep=i;
            if(analysis.nodes[i].id==QStringLiteral("AuditRemove"))remove=i;
        }
        QVERIFY(keep>=0 && remove>=0);
        sc2dh::refs::UnifiedReferenceIndex index; index.build(analysis);
        QVERIFY(index.hasNonRewritableStrongReferenceToId(QStringLiteral("AuditRemove"),QStringLiteral("cunit")));
        const MergeRequest request{keep,{remove}};
        QVERIFY(!MergeService().preview(analysis,request).valid);
        const auto result=batch ? MergeService().applyBatch(analysis,{request},dir.path(),{})
                                : MergeService().apply(analysis,request,dir.path(),{});
        QVERIFY(!result.success || (result.nodesDeleted==0 && result.skippedMerges>0));
        QFile xml(data); QVERIFY(xml.open(QIODevice::ReadOnly)); QCOMPARE(xml.readAll(),catalog);
        QFile galaxy(script); QVERIFY(galaxy.open(QIODevice::ReadOnly)); QCOMPARE(galaxy.readAll(),source);
    }
}

void CoreTests::galaxyOpaqueStringBlocksRename()
{
    QTemporaryDir dir;const QString data=QDir(dir.path()).filePath(QStringLiteral("Data.xml"));
    const QByteArray original=QByteArrayLiteral("<Catalog><CUnit id=\"AuditOld\"/></Catalog>");
    QVERIFY(writeTextFile(data,original));
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("MapScript.galaxy")),QByteArrayLiteral("void Audit(){ UnknownConsumer(\"AuditOld\"); }")));
    AnalysisResult analysis;QString error;QVERIFY(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error));
    RenamePlan plan;plan.valid=true;RenamePlanItem item;item.nodeIndex=0;item.oldId=QStringLiteral("AuditOld");item.newId=QStringLiteral("AuditNew");item.selected=true;plan.items<<item;
    QVERIFY(!ReferenceRenamer().preview(analysis,plan).valid);
    QVERIFY(!ReferenceRenamer().apply(analysis,plan,dir.path(),{}).success);
    QFile xml(data);QVERIFY(xml.open(QIODevice::ReadOnly));QCOMPARE(xml.readAll(),original);
}

void CoreTests::actorUnitBirthTokenCreatesUsageRoot()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).filePath(QStringLiteral("Data.xml")),QByteArrayLiteral("<Catalog><CUnit id=\"AuditUnit\"/><CActorUnit id=\"AuditActor\"><?token id=\"unitName\" value=\"AuditUnit\"?><On Terms=\"UnitBirth.##unitName##\" Send=\"Create\"/></CActorUnit></Catalog>")));
    AnalysisResult analysis;QString error;
    QVERIFY(FolderAnalyzer().analyzeFolder(dir.path(),{QStringLiteral("AuditUnit")},&analysis,&error));
    for(const auto &candidate:analysis.unusedCandidates)
        if(analysis.nodes[candidate.nodeIndex].id==QStringLiteral("AuditActor")) QVERIFY(candidate.state!=CandidateState::Safe);
}

void CoreTests::initTestCase()
{
    qputenv("SC2DH_ENABLE_TEST_REFS", "1");
}

void CoreTests::analysisCompletenessIsCompleteWhenAllSourcesParse()
{
    QTemporaryDir dir;
    QString root;
    QVERIFY(createSampleFolder(&dir, &root));

    AnalysisResult analysis;
    QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(root, {}, &analysis, &error), qPrintable(error));
    QCOMPARE(analysis.completeness, AnalysisCompleteness::Complete);
    QVERIFY(analysis.sourceDiscoveryComplete);
    QVERIFY(analysis.referenceExtractionComplete);
    QVERIFY(analysis.dependencyGraphComplete);
    QVERIFY(analysis.parseErrors.isEmpty());
    QVERIFY(!analysis.sourceRevisions.isEmpty());
    QCOMPARE(analysis.optimizationSettingsRevision, optimizationSettingsFingerprint());
    QVERIFY(canApplyDestructiveChanges(analysis).allowed);

    analysis.optimizationSettingsRevision = QByteArrayLiteral("stale-settings");
    const auto staleSettings = canApplyDestructiveChanges(analysis);
    QVERIFY(!staleSettings.allowed);
    QCOMPARE(staleSettings.errorCode, OperationErrorCode::SourceChanged);
    QVERIFY(staleSettings.reason.contains(QStringLiteral("settings"), Qt::CaseInsensitive));
}

void CoreTests::parseErrorBlocksFalseSafeUnused()
{
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("GameData")));
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/UnitData.xml")),
                          QByteArrayLiteral("<Catalog><CUnit id=\"MyUnit\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/BrokenActorData.xml")),
                          QByteArrayLiteral("<Catalog><CActorUnit id=\"Broken\" unitName=\"MyUnit\">")));

    AnalysisResult analysis;
    QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    QCOMPARE(analysis.completeness, AnalysisCompleteness::Partial);
    QCOMPARE(analysis.parseErrors.size(), 1);
    QVERIFY(analysis.possibleUnusedNodeIndices.isEmpty());

    const auto candidate = std::find_if(analysis.unusedCandidates.cbegin(), analysis.unusedCandidates.cend(),
                                        [&analysis](const UnusedCandidateInfo &item) {
                                            return item.nodeIndex >= 0
                                                && item.nodeIndex < analysis.nodes.size()
                                                && analysis.nodes[item.nodeIndex].id == QStringLiteral("MyUnit");
                                        });
    QVERIFY(candidate != analysis.unusedCandidates.cend());
    QCOMPARE(candidate->state, CandidateState::Blocked);
    QCOMPARE(candidate->removalSafety, RemovalSafety::BlockedIncompleteAnalysis);
    QCOMPARE(candidate->usageState, UsageState::Blocked);
    QVERIFY(candidate->reason.contains(QStringLiteral("incomplete analysis"), Qt::CaseInsensitive));
}

void CoreTests::incompleteAnalysisRejectsDestructiveApply()
{
    QTemporaryDir dir;
    const QString unitPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("UnitData.xml"));
    QVERIFY(writeTextFile(unitPath, QByteArrayLiteral("<Catalog><CUnit id=\"MyUnit\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("BrokenActorData.xml")),
                          QByteArrayLiteral("<Catalog><CActorUnit id=\"Broken\" unitName=\"MyUnit\">")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    QString backup;
    QStringList changed;
    int removed = -1;
    int skipped = -1;
    QVERIFY(!analyzer.applySelectedChanges(analysis, {0}, dir.path(), {},
                                           &backup, &error, &changed, &removed, &skipped));
    QVERIFY(error.contains(QStringLiteral("analysis-incomplete")));
    QFile original(unitPath);
    QVERIFY(original.open(QIODevice::ReadOnly));
    QVERIFY(original.readAll().contains("MyUnit"));
}

void CoreTests::changedSourceRejectsStaleDestructiveApply()
{
    QTemporaryDir dir;
    const QString dataPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Data.xml"));
    QVERIFY(writeTextFile(dataPath, QByteArrayLiteral("<Catalog><CEffect id=\"Orphan\"/></Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    QCOMPARE(analysis.completeness, AnalysisCompleteness::Complete);
    QCOMPARE(analysis.possibleUnusedNodeIndices.size(), 1);

    QVERIFY(writeTextFile(dataPath, QByteArrayLiteral("<Catalog><CEffect id=\"Orphan\"/><CUnit id=\"NewUnit\"/></Catalog>")));
    QString backup;
    QStringList changed;
    int removed = -1;
    int skipped = -1;
    QVERIFY(!analyzer.applySelectedChanges(analysis, analysis.possibleUnusedNodeIndices,
                                           dir.path(), {}, &backup, &error,
                                           &changed, &removed, &skipped));
    QVERIFY(error.contains(QStringLiteral("source-changed")));
    QVERIFY(error.contains(QStringLiteral("stale"), Qt::CaseInsensitive));
    QFile current(dataPath);
    QVERIFY(current.open(QIODevice::ReadOnly));
    QVERIFY(current.readAll().contains("NewUnit"));
}

void CoreTests::unrelatedIdenticalBodiesAreAllowed()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("Data.xml")), QByteArrayLiteral(
        "<Catalog><CEffect id=\"VasselAttack\"><Amount value=\"5\"/></CEffect>"
        "<CEffect id=\"VasselReady\"><Amount value=\"5\"/></CEffect></Catalog>")));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error));
    QCOMPARE(analysis.duplicateContentGroups.size(), 1);
    const DuplicateContentGroup &group = analysis.duplicateContentGroups.front();
    QVERIFY(group.mergeCandidate);
    QVERIFY(!group.autoRecommended);
    QCOMPARE(group.commonIdMask, QStringLiteral("unrelated IDs"));
    for (const DataNode &node : analysis.nodes) QVERIFY(node.duplicateContent);
}

void CoreTests::folderAnalysisStoresFullXmlSource()
{
    QTemporaryDir dir; QString root; QVERIFY(createSampleFolder(&dir, &root));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY(analyzer.analyzeFolder(root, {}, &analysis, &error));
    const QString path = QDir(root).absoluteFilePath(QStringLiteral("GameData/A.xml"));
    QVERIFY(analysis.sourceXmlByFile.contains(path));
    QVERIFY(analysis.sourceXmlByFile.value(path).contains(QStringLiteral("<CUnit id=\"UnitA\"")));
}

void CoreTests::folderAnalysisCanBeCancelled()
{
    QTemporaryDir dir; QString root; QVERIFY(createSampleFolder(&dir, &root));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error; bool cancel = false; int updates = 0;
    const bool success = analyzer.analyzeFolder(root, {}, &analysis, &error,
        [&cancel, &updates](int current, int, const QString &) { ++updates; if (current >= 0) cancel = true; },
        [&cancel] { return cancel; });
    QVERIFY(!success);
    QCOMPARE(error, QStringLiteral("Analysis canceled."));
    QVERIFY(updates > 0);
}

void CoreTests::dataCollectionAliasMapping()
{
    DataCollectionAliasMapper mapper;
    const auto alias = [&mapper](const QString &type, const QString &id, UnitFamilyRole role) {
        DataNode node; node.elementName = type; node.id = id; return mapper.aliasFor(node, QStringLiteral("Vassel"), role);
    };
    QCOMPARE(alias(QStringLiteral("CUnit"), QStringLiteral("Vassel"), UnitFamilyRole::Unit), QStringLiteral("Unit,Vassel"));
    QCOMPARE(alias(QStringLiteral("CActorUnit"), QStringLiteral("VasselActor"), UnitFamilyRole::Actor), QStringLiteral("Actor,VasselActor"));
    QCOMPARE(alias(QStringLiteral("CActorUnit"), QStringLiteral("Vassel@Actor"), UnitFamilyRole::Actor), QStringLiteral("Actor,Vassel@Actor"));
    QCOMPARE(alias(QStringLiteral("CTexture"), QStringLiteral("Vassel@Texture"), UnitFamilyRole::Other), QStringLiteral("Texture,Vassel@Texture"));
    QCOMPARE(alias(QStringLiteral("CRequirementNode"), QStringLiteral("Vassel@RequirementNode"), UnitFamilyRole::Other), QStringLiteral("RequirementNode,Vassel@RequirementNode"));
    QCOMPARE(alias(QStringLiteral("CConversationState"), QStringLiteral("Vassel@Conversation"), UnitFamilyRole::Other), QStringLiteral("ConversationState,Vassel@Conversation"));
}

void CoreTests::dataCollectionCreatePreviewAndApply()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Family.xml"));
    const QByteArray original = QByteArrayLiteral(
        "<Catalog><CUnit id=\"Vassel@Unit\" refs=\"Vassel@Actor Vassel@Button Vassel@Model Vassel@Attack Vassel@Ready Vassel@Weapon Vassel@AttackDamage\"/>"
        "<CActorUnit id=\"Vassel@Actor\" unitName=\"Vassel@Unit\"/><CButton id=\"Vassel@Button\"/><CModel id=\"Vassel@Model\"/>"
        "<CSound id=\"Vassel@Attack\"/><CSound id=\"Vassel@Ready\"/><CWeapon id=\"Vassel@Weapon\"/><CEffect id=\"Vassel@AttackDamage\"/></Catalog>");
    QVERIFY(writeTextFile(path, original));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error));
    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(analysis, DataCollectionMode::Unit);
    QCOMPARE(families.size(), 1);
    DataCollectionBuildRequest request; request.family = families.front();
    DataCollectionUnitBuilder builder;
    const DataCollectionPreviewReport preview = builder.preview(analysis, request);
    QVERIFY(preview.valid);
    QVERIFY(!preview.existingCollection);
    QVERIFY(preview.generatedXml.contains(QStringLiteral("<CDataCollectionUnit id=\"Vassel\"")));
    QVERIFY(!preview.generatedXml.contains(QStringLiteral("parent=")));
    QVERIFY(preview.generatedXml.startsWith(QStringLiteral("<?xml")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("<Catalog>")));
    QVERIFY(preview.targetFile.endsWith(QStringLiteral("DataCollectionData.xml")));
    DataCollectionBuildRequest orderedRequest = request;
    orderedRequest.parent = QStringLiteral("UnitGround");
    const QString orderedXml = builder.preview(analysis, orderedRequest).generatedXml;
    const qsizetype firstPattern = orderedXml.indexOf(QStringLiteral("<CDataCollectionPattern"));
    const qsizetype firstTemplate = orderedXml.indexOf(QStringLiteral(" default=\"1\""));
    const qsizetype firstRecord = orderedXml.indexOf(QStringLiteral("<DataRecord"));
    QVERIFY(firstPattern >= 0);
    QVERIFY(firstTemplate > firstPattern);
    QVERIFY(firstRecord > firstTemplate);
    QVERIFY(preview.listfileNeedsUpdate);
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Entry=\"Actor,Vassel@Actor\"")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Entry=\"Weapon,Vassel@Weapon\"")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Entry=\"Effect,Vassel@AttackDamage\"")));
    DataCollectionBuildRequest renamedRequest = request;
    renamedRequest.requestedUnitId = QStringLiteral("VasselRenamed");
    const DataCollectionPreviewReport renamedPreview = builder.preview(analysis, renamedRequest);
    QVERIFY(!renamedPreview.valid);
    QVERIFY(renamedPreview.warnings.join(QStringLiteral(" ")).contains(QStringLiteral("Collection ID")));
    QFile unchanged(path); QVERIFY(unchanged.open(QIODevice::ReadOnly)); QCOMPARE(unchanged.readAll(), original); unchanged.close();
    const int buttonAt = preview.generatedXml.indexOf(QStringLiteral("Button,Vassel@Button"));
    const int unitAt = preview.generatedXml.indexOf(QStringLiteral("Unit,Vassel@Unit"));
    const int actorAt = preview.generatedXml.indexOf(QStringLiteral("Actor,Vassel@Actor"));
    const int modelAt = preview.generatedXml.indexOf(QStringLiteral("Model,Vassel@Model"));
    const int soundAt = preview.generatedXml.indexOf(QStringLiteral("Sound,Vassel@Attack"));
    const int weaponAt = preview.generatedXml.indexOf(QStringLiteral("Weapon,Vassel@Weapon"));
    const int effectAt = preview.generatedXml.indexOf(QStringLiteral("Effect,Vassel@AttackDamage"));
    QVERIFY(buttonAt < unitAt && unitAt < actorAt && actorAt < modelAt && modelAt < soundAt && soundAt < weaponAt && weaponAt < effectAt);
    const DataCollectionApplyResult applied = builder.apply(analysis, request, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));
    QVERIFY(QFileInfo(applied.backupFolder).exists());
    QFile unchangedAfter(path); QVERIFY(unchangedAfter.open(QIODevice::ReadOnly)); QCOMPARE(unchangedAfter.readAll(), original); unchangedAfter.close();
    QFile output(QDir(dir.path()).absoluteFilePath(QStringLiteral("DataCollectionData.xml")));
    QVERIFY(output.open(QIODevice::ReadOnly)); const QString xml = QString::fromUtf8(output.readAll());
    QVERIFY(xml.contains(QStringLiteral("CDataCollectionUnit id=\"Vassel\"")));
    QVERIFY(!xml.contains(QStringLiteral("id=\"Vassel@")));
    QFile listfile(QDir(dir.path()).absoluteFilePath(QStringLiteral("(listfile)")));
    QVERIFY(listfile.open(QIODevice::ReadOnly));
    QVERIFY(QString::fromUtf8(listfile.readAll()).contains(QStringLiteral("DataCollectionData.xml")));
}

void CoreTests::dataCollectionFallbackDetectsCustomFamiliesWithoutAtSign()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Family.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CUnit id=\"Archon\" actor=\"ArchonActor\" button=\"ArchonButton\" weapon=\"ArchonWeapon\"/>"
        "<CActorUnit id=\"ArchonActor\" unitName=\"Archon\" model=\"ArchonModel\"/>"
        "<CButton id=\"ArchonButton\"/>"
        "<CWeapon id=\"ArchonWeapon\"/>"
        "<CModel id=\"ArchonModel\"/>"
        "</Catalog>")));
    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(analysis, DataCollectionMode::Unit);
    QCOMPARE(families.size(), 1);
    QCOMPARE(families.front().rootId, QStringLiteral("Archon"));

    DataCollectionBuildRequest request;
    request.family = families.front();
    DataCollectionUnitBuilder builder;
    const DataCollectionPreviewReport preview = builder.preview(analysis, request);
    QVERIFY(preview.valid);
    QVERIFY(preview.generatedXml.contains(QStringLiteral("<CDataCollectionUnit id=\"Archon\"")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Entry=\"Unit,Archon\"")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Entry=\"Actor,ArchonActor\"")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Entry=\"Button,ArchonButton\"")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Entry=\"Weapon,ArchonWeapon\"")));
    QVERIFY(preview.warnings.join(QStringLiteral(" ")).contains(QStringLiteral("non-standard")));
}

void CoreTests::dataCollectionUnitAbilWeaponModeSplitsRoots()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Gargantua.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CUnit id=\"Gargantua\"><AbilArray Link=\"Gargantua_Jump\"/><WeaponArray Link=\"Gargantua_Weapon\"/></CUnit>"
        "<CActorUnit id=\"Gargantua\"/><CModel id=\"Gargantua@Portrait\"/>"
        "<CAbilEffectTarget id=\"Gargantua_Jump\"><Effect value=\"Gargantua_Jump@Damage\"/></CAbilEffectTarget>"
        "<CEffectDamage id=\"Gargantua_Jump@Damage\"/>"
        "<CWeaponLegacy id=\"Gargantua_Weapon\"><Effect value=\"Gargantua_Weapon@Damage\"/></CWeaponLegacy>"
        "<CEffectDamage id=\"Gargantua_Weapon@Damage\"/>"
        "<CDataCollectionUnit id=\"Gargantua\"><DataRecord Entry=\"Unit,Gargantua\"/>"
        "<DataRecord Entry=\"Abil,Gargantua_Jump\"/><DataRecord Entry=\"Weapon,Gargantua_Weapon\"/></CDataCollectionUnit>"
        "</Catalog>")));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(analysis, DataCollectionMode::UnitAbilWeapon);
    const auto findFamily = [&](const QString &id) {
        return std::find_if(families.cbegin(), families.cend(), [&](const UnitFamily &family) { return family.rootId == id; });
    };
    const auto unit = findFamily(QStringLiteral("Gargantua"));
    const auto ability = findFamily(QStringLiteral("Gargantua_Jump"));
    const auto weapon = findFamily(QStringLiteral("Gargantua_Weapon"));
    QVERIFY(unit != families.cend()); QVERIFY(ability != families.cend()); QVERIFY(weapon != families.cend());
    QCOMPARE(unit->recommendedParent, QStringLiteral("UnitGround"));
    QCOMPARE(ability->recommendedParent, QStringLiteral("AbilityBase"));
    QCOMPARE(weapon->recommendedParent, QStringLiteral("Weapon_Instant"));
    DataCollectionBuildRequest request; request.family = *unit;
    const DataCollectionPreviewReport preview = DataCollectionUnitBuilder().preview(analysis, request);
    QVERIFY(preview.recordsToRemove.isEmpty());
    QVERIFY(preview.generatedXml.contains(QStringLiteral("<CDataCollectionAbil id=\"Gargantua_Jump\" parent=\"AbilityBase\">")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("<CDataCollection id=\"Gargantua_Weapon\" parent=\"Weapon_Instant\">")));
    QCOMPARE(preview.recordsToMove.size(), 2);
    const DataCollectionApplyResult applied = DataCollectionUnitBuilder().apply(analysis, request, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));
    QCOMPARE(applied.recordsRemoved, 0);
    QFile updated(path); QVERIFY(updated.open(QIODevice::ReadOnly)); const QByteArray updatedXml = updated.readAll();
    QCOMPARE(updatedXml.count("Entry=\"Abil,Gargantua_Jump\""), 2);
    QCOMPARE(updatedXml.count("Entry=\"Weapon,Gargantua_Weapon\""), 2);
    QVERIFY(updatedXml.contains("id=\"Gargantua_Jump\""));
    QVERIFY(updatedXml.contains("id=\"Gargantua_Weapon\""));
    QVERIFY(updatedXml.contains("id=\"Gargantua\" parent=\"UnitGround\""));
    QVERIFY(updatedXml.contains("id=\"Gargantua_Jump\" parent=\"AbilityBase\""));
    QVERIFY(updatedXml.contains("id=\"Gargantua_Weapon\" parent=\"Weapon_Instant\""));
    QVERIFY(updatedXml.contains("id=\"AbilityPattern_Missile\""));
    QVERIFY(updatedXml.contains("id=\"WeaponPattern_Base\""));
    QVERIFY(updatedXml.contains("Entry=\"Abil,Gargantua_Jump\""));
    QVERIFY(updatedXml.contains("Entry=\"Weapon,Gargantua_Weapon\""));
}

void CoreTests::dataCollectionTypedPreservesLegacyNonScopedAbilityRecords()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Ability.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CDataCollectionPattern id=\"AbilityPattern_Base\"/>"
        "<CDataCollectionAbil default=\"1\" id=\"AbilityBase\"><Pattern value=\"AbilityPattern_Base\"/></CDataCollectionAbil>"
        "<CAbilEffectTarget id=\"AdeptStage2\" refs=\"InfestedTerransCreateEgg2 LegacyMover\"/>"
        "<CButton id=\"AdeptPassive\"/><CButton id=\"AdeptPhaseShift\"/>"
        "<CActorUnit id=\"Adept\"/><CActorUnit id=\"Adept2\"/>"
        "<CEffectCreateUnit id=\"InfestedTerransCreateEgg2\"/>"
        "<CEffectDamage id=\"InfestedTerransImpact2\"/>"
        "<CEffectSet id=\"InfestedTerransInitialSet2\"/>"
        "<CMover id=\"LegacyMover\"/>"
        "<CDataCollectionAbil id=\"AdeptStage2\" parent=\"AbilityBase\">"
        "<DataRecord Entry=\"Button,AdeptPassive\"/>"
        "<DataRecord Entry=\"Button,AdeptPhaseShift\"/>"
        "<DataRecord Entry=\"Actor,Adept\"/>"
        "<DataRecord Entry=\"Actor,Adept2\"/>"
        "<DataRecord Entry=\"Abil,AdeptStage2\"/>"
        "<DataRecord Entry=\"Effect,InfestedTerransCreateEgg2\"/>"
        "<DataRecord Entry=\"Effect,InfestedTerransImpact2\"/>"
        "<DataRecord Entry=\"Effect,InfestedTerransInitialSet2\"/>"
        "<DataRecord Entry=\"Mover,LegacyMover\"/>"
        "</CDataCollectionAbil>"
        "</Catalog>")));
    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(
        analysis, DataCollectionMode::UnitAbilWeapon);
    const auto family = std::find_if(families.cbegin(), families.cend(), [](const UnitFamily &value) {
        return value.rootId == QStringLiteral("AdeptStage2")
            && value.entityType == DataCollectionEntityType::Ability;
    });
    QVERIFY(family != families.cend());
    QCOMPARE(family->recommendedParent, QStringLiteral("AbilityMisssile"));

    DataCollectionBuildRequest request;
    request.family = *family;
    const DataCollectionPreviewReport preview = DataCollectionUnitBuilder().preview(analysis, request, &families);
    QVERIFY2(preview.valid, qPrintable(preview.warnings.join(QStringLiteral("; "))));
    QVERIFY(preview.existingRecordsPreserved.contains(QStringLiteral("Button,AdeptPassive")));
    QVERIFY(preview.existingRecordsPreserved.contains(QStringLiteral("Actor,Adept")));
    QVERIFY(preview.existingRecordsPreserved.contains(QStringLiteral("Effect,InfestedTerransImpact2")));
    QVERIFY(preview.existingRecordsPreserved.contains(QStringLiteral("Mover,LegacyMover")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Entry=\"Button,AdeptPassive\"")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Entry=\"Actor,Adept2\"")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Entry=\"Effect,InfestedTerransInitialSet2\"")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Entry=\"Mover,LegacyMover\"")));
}

void CoreTests::dataCollectionTypedSplitPreservesEveryCatalogRecord()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Titan.xml"));
    const QStringList records{
        QStringLiteral("Unit,Titan"), QStringLiteral("Actor,TitanActor"), QStringLiteral("Model,TitanModel"),
        QStringLiteral("Sound,TitanDeath"), QStringLiteral("Button,TitanButton"),
        QStringLiteral("Abil,TitanLeap"), QStringLiteral("Button,TitanLeapButton"),
        QStringLiteral("Effect,TitanLeapSet"), QStringLiteral("Effect,TitanLeapDamage"),
        QStringLiteral("Validator,TitanLeapRange"), QStringLiteral("Mover,TitanLeapMover"),
        QStringLiteral("Weapon,TitanGun"), QStringLiteral("Effect,TitanGunDamage"),
        QStringLiteral("Upgrade,TitanUpgrade"), QStringLiteral("Effect,TitanUpgradeApply"),
        QStringLiteral("Requirement,TitanUpgradeRequirement"), QStringLiteral("RequirementNode,TitanUpgradeNode")
    };
    QString collectionRecords;
    for (const QString &record : records)
        collectionRecords += QStringLiteral("<DataRecord Entry=\"%1\"/>").arg(record);
    const QString xml = QStringLiteral(
        "<Catalog>"
        "<CUnit id=\"Titan\" refs=\"TitanActor TitanButton TitanLeap TitanGun TitanUpgrade\"/>"
        "<CActorUnit id=\"TitanActor\" unitName=\"Titan\" refs=\"TitanModel TitanDeath\"/>"
        "<CModel id=\"TitanModel\"/><CSound id=\"TitanDeath\"/><CButton id=\"TitanButton\"/>"
        "<CAbilEffectTarget id=\"TitanLeap\" refs=\"TitanLeapButton TitanLeapSet TitanLeapMover\"/>"
        "<CButton id=\"TitanLeapButton\"/><CEffectSet id=\"TitanLeapSet\" refs=\"TitanLeapDamage\"/>"
        "<CEffectDamage id=\"TitanLeapDamage\" refs=\"TitanLeapRange\"/><CValidatorUnitCompareRange id=\"TitanLeapRange\"/>"
        "<CMover id=\"TitanLeapMover\"/>"
        "<CWeaponLegacy id=\"TitanGun\" refs=\"TitanGunDamage\"/><CEffectDamage id=\"TitanGunDamage\"/>"
        "<CUpgrade id=\"TitanUpgrade\" refs=\"TitanUpgradeApply\"/><CEffectModifyUnit id=\"TitanUpgradeApply\" refs=\"TitanUpgradeRequirement\"/>"
        "<CRequirement id=\"TitanUpgradeRequirement\" refs=\"TitanUpgradeNode\"/><CRequirementNode id=\"TitanUpgradeNode\"/>"
        "<CDataCollectionUnit id=\"Titan\">%1</CDataCollectionUnit>"
        "</Catalog>").arg(collectionRecords);
    QVERIFY(writeTextFile(path, xml.toUtf8()));

    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(
        analysis, DataCollectionMode::UnitAbilWeapon);
    QSet<int> allObjects;
    for (const UnitFamily &family : families)
        for (const UnitFamilyObject &object : family.objects) allObjects.insert(object.nodeIndex);
    QCOMPARE(allObjects.size(), 13); // Upgrade and its helper chain are not roots in UnitAbilWeapon mode.
    for (const QString &root : {QStringLiteral("Titan"), QStringLiteral("TitanLeap"),
                                QStringLiteral("TitanGun")})
        QVERIFY(std::any_of(families.cbegin(), families.cend(), [&](const UnitFamily &family) { return family.rootId == root; }));
    QVERIFY(std::none_of(families.cbegin(), families.cend(), [](const UnitFamily &family) {
        return family.rootId == QStringLiteral("TitanUpgrade");
    }));

    const auto unit = std::find_if(families.cbegin(), families.cend(), [](const UnitFamily &family) {
        return family.rootId == QStringLiteral("Titan");
    });
    QVERIFY(unit != families.cend());
    DataCollectionBuildRequest request; request.family = *unit;
    const DataCollectionPreviewReport preview = DataCollectionUnitBuilder().preview(analysis, request);
    QVERIFY2(preview.valid, qPrintable(preview.warnings.join(QStringLiteral("; "))));
    QCOMPARE(preview.recordsToMove.size(), 2);
    QCOMPARE(preview.falsePositiveAssociations.size(), 4);
    QVERIFY(preview.warnings.join(QStringLiteral(" ")).contains(QStringLiteral("preserved in no-loss mode")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("id=\"TitanLeap\"")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Entry=\"Mover,TitanLeapMover\"")));
    QVERIFY(preview.manualReviewObjects.contains(QStringLiteral("Upgrade,TitanUpgrade")));
}

void CoreTests::dataCollectionPreservationRestoresLossyXml()
{
    QByteArray baseline = QByteArrayLiteral(
        "<Catalog>"
        "<CDataCollectionUnit id=\"Alpha\">"
        "<DataRecord Entry=\"Unit,Alpha\" keep=\"1\"/>"
        "<DataRecord Entry=\"Actor,AlphaActor\"/>"
        "<DataRecord Entry=\"Actor,AlphaActor\" duplicate=\"1\"/>"
        "</CDataCollectionUnit>"
        "<CDataCollection id=\"WeaponAlpha\">"
        "<DataRecord Entry=\"Weapon,WeaponAlpha\"/>"
        "<DataRecord Entry=\"Effect,LegacyDamage\"/>"
        "</CDataCollection>"
        "</Catalog>");
    QByteArray lossy = QByteArrayLiteral(
        "<Catalog>"
        "<CDataCollectionUnit id=\"Alpha\">"
        "<DataRecord Entry=\"Unit,Alpha\"/>"
        "<DataRecord Entry=\"Behavior,NewBuff\"/>"
        "</CDataCollectionUnit>"
        "</Catalog>");

    DataCollectionPreservationReport report;
    QString error;
    QVERIFY2(restoreMissingDataCollectionRecords(baseline, &lossy, &report, &error), qPrintable(error));
    QCOMPARE(report.missingBeforeRestore, 4);
    QCOMPARE(report.restoredRecords, 4);
    QCOMPARE(report.missingAfterRestore, 0);
    QCOMPARE(report.addedRecords, 1);
    QVERIFY(lossy.contains("Entry=\"Actor,AlphaActor\""));
    QCOMPARE(lossy.count("Entry=\"Actor,AlphaActor\""), 2);
    QVERIFY(lossy.contains("duplicate=\"1\""));
    QVERIFY(lossy.contains("Entry=\"Effect,LegacyDamage\""));
    QVERIFY(lossy.contains("Entry=\"Behavior,NewBuff\""));
}

void CoreTests::dataCollectionMigrationPreservesExistingTargetRecords()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Carrier.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CUnit id=\"Carrier\"><AbilArray Link=\"Launch\"/></CUnit>"
        "<CAbilEffectTarget id=\"Launch\"><Effect value=\"LaunchEffect\"/></CAbilEffectTarget>"
        "<CEffectDamage id=\"LaunchEffect\"/>"
        "<CUpgrade id=\"LegacyUpgrade\"/>"
        "<CDataCollectionUnit id=\"Carrier\"><DataRecord Entry=\"Unit,Carrier\"/>"
        "<DataRecord Entry=\"Abil,Launch\"/></CDataCollectionUnit>"
        "<CDataCollectionAbil id=\"Launch\"><DataRecord Entry=\"Upgrade,LegacyUpgrade\"/></CDataCollectionAbil>"
        "</Catalog>")));

    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(
        analysis, DataCollectionMode::UnitAbilWeapon);
    const auto unit = std::find_if(families.cbegin(), families.cend(), [](const UnitFamily &family) {
        return family.rootId == QStringLiteral("Carrier");
    });
    QVERIFY(unit != families.cend());

    DataCollectionBuildRequest request; request.family = *unit;
    const DataCollectionPreviewReport preview = DataCollectionUnitBuilder().preview(analysis, request, &families);
    QVERIFY2(preview.valid, qPrintable(preview.warnings.join(QStringLiteral("; "))));
    QVERIFY(preview.recordsToRemove.isEmpty());
    QVERIFY(std::any_of(preview.recordsToMove.cbegin(), preview.recordsToMove.cend(), [](const QString &move) {
        return move.startsWith(QStringLiteral("Abil,Launch -> Launch"));
    }));

    const DataCollectionApplyResult applied = DataCollectionUnitBuilder().apply(
        analysis, request, dir.path(), {}, true, &families);
    QVERIFY2(applied.success, qPrintable(applied.error));
    QCOMPARE(applied.recordsRemoved, 0);

    QFile updated(path);
    QVERIFY(updated.open(QIODevice::ReadOnly));
    const QByteArray updatedXml = updated.readAll();
    QVERIFY(updatedXml.contains("Entry=\"Upgrade,LegacyUpgrade\""));
    QCOMPARE(updatedXml.count("Entry=\"Abil,Launch\""), 2);
}

void CoreTests::dataCollectionTypedSplitAssignsCanonicalSharedOwnership()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Shared.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog><CUnit id=\"SharedUnit\" refs=\"AbilityOne AbilityTwo\"/>"
        "<CAbilEffectTarget id=\"AbilityOne\" refs=\"SharedEffect\"/>"
        "<CAbilEffectTarget id=\"AbilityTwo\" refs=\"SharedEffect\"/>"
        "<CEffectDamage id=\"SharedEffect\"/>"
        "<CDataCollectionUnit id=\"SharedUnit\">"
        "<DataRecord Entry=\"Unit,SharedUnit\"/><DataRecord Entry=\"Abil,AbilityOne\"/>"
        "<DataRecord Entry=\"Abil,AbilityTwo\"/><DataRecord Entry=\"Effect,SharedEffect\"/>"
        "</CDataCollectionUnit></Catalog>")));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(
        analysis, DataCollectionMode::UnitAbilWeapon);
    const auto contains = [&](const QString &root, const QString &id) {
        const auto family = std::find_if(families.cbegin(), families.cend(), [&](const UnitFamily &value) {
            return value.rootId == root;
        });
        if (family == families.cend()) return false;
        return std::any_of(family->objects.cbegin(), family->objects.cend(), [&](const UnitFamilyObject &object) {
            return analysis.nodes[object.nodeIndex].id == id;
        });
    };
    QVERIFY(contains(QStringLiteral("AbilityOne"), QStringLiteral("SharedEffect")));
    QVERIFY(!contains(QStringLiteral("AbilityTwo"), QStringLiteral("SharedEffect")));
    const auto ability = std::find_if(families.cbegin(), families.cend(), [](const UnitFamily &family) {
        return family.rootId == QStringLiteral("AbilityOne");
    });
    QVERIFY(ability != families.cend());
    const auto shared = std::find_if(ability->objects.cbegin(), ability->objects.cend(), [&](const UnitFamilyObject &object) {
        return analysis.nodes[object.nodeIndex].id == QStringLiteral("SharedEffect");
    });
    QVERIFY(shared != ability->objects.cend());
    QCOMPARE(shared->role, UnitFamilyRole::Effect);
    QCOMPARE(shared->confidence, QStringLiteral("Shared canonical"));
    DataCollectionBuildRequest request; request.family = *ability;
    request.confirmNonStandard = true;
    const DataCollectionPreviewReport preview = DataCollectionUnitBuilder().preview(analysis, request, &families);
    QVERIFY2(preview.valid, qPrintable(preview.warnings.join(QStringLiteral("; "))));
    QCOMPARE(preview.generatedXml.count(QStringLiteral("Entry=\"Effect,SharedEffect\"")), 1);

    for (const QString &root : {QStringLiteral("SharedUnit"), QStringLiteral("AbilityOne"), QStringLiteral("AbilityTwo")}) {
        const QVector<UnitFamily> refreshedFamilies = UnitFamilyDetector().detectCollectionFamilies(
            analysis, DataCollectionMode::UnitAbilWeapon);
        const auto family = std::find_if(refreshedFamilies.cbegin(), refreshedFamilies.cend(), [&](const UnitFamily &value) {
            return value.rootId == root;
        });
        QVERIFY(family != refreshedFamilies.cend());
        DataCollectionBuildRequest applyRequest;
        applyRequest.family = *family;
        applyRequest.requestedUnitId = root;
        applyRequest.confirmNonStandard = true;
        for (const UnitFamilyObject &object : family->objects)
            applyRequest.includedNodeIndices.insert(object.nodeIndex);
        const DataCollectionApplyResult applied = DataCollectionUnitBuilder().apply(
            analysis, applyRequest, dir.path(), {}, true, &refreshedFamilies);
        QVERIFY2(applied.success, qPrintable(applied.error));
        QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    }
    QFile updated(path);
    QVERIFY(updated.open(QIODevice::ReadOnly));
    const QByteArray updatedXml = updated.readAll();
    QCOMPARE(updatedXml.count("Entry=\"Effect,SharedEffect\""), 2);
}

void CoreTests::dataCollectionMigrationRollbackRestoresAllCollections()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Gargantua.xml"));
    const QByteArray original = QByteArrayLiteral(
        "<Catalog><CPlacedUnit id=\"Placed\" Unit=\"Gargantua\"/>"
        "<CUnit id=\"Gargantua\"><AbilArray Link=\"Gargantua_Jump\"/><WeaponArray Link=\"Gargantua_Weapon\"/></CUnit>"
        "<CAbilEffectTarget id=\"Gargantua_Jump\"/><CWeaponLegacy id=\"Gargantua_Weapon\"/>"
        "<CDataCollectionUnit id=\"Gargantua\" parent=\"UnitGround\"><DataRecord Entry=\"Unit,Gargantua\"/>"
        "<DataRecord Entry=\"Abil,Gargantua_Jump\"/><DataRecord Entry=\"Weapon,Gargantua_Weapon\"/></CDataCollectionUnit></Catalog>");
    QVERIFY(writeTextFile(path, original));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(analysis, DataCollectionMode::UnitAbilWeapon);
    const auto unit = std::find_if(families.cbegin(), families.cend(), [](const UnitFamily &family) { return family.rootId == QStringLiteral("Gargantua"); });
    QVERIFY(unit != families.cend());
    DataCollectionBuildRequest request; request.family = *unit;
    DataCollectionUnitBuilder builder; builder.setFailureInjectionStep(QStringLiteral("after-commit"));
    const DataCollectionApplyResult applied = builder.apply(analysis, request, dir.path(), {});
    QVERIFY(!applied.success);
    QFile restored(path); QVERIFY(restored.open(QIODevice::ReadOnly)); QCOMPARE(restored.readAll(), original);
    QVERIFY(!QFileInfo::exists(QDir(dir.path()).absoluteFilePath(QStringLiteral("(listfile)"))));
}

void CoreTests::dataCollectionPatternInheritanceValidation()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("Patterns.xml")), QByteArrayLiteral(R"xml(
<Catalog>
  <CDataCollectionPattern id="UnitPattern_Base"/>
  <CDataCollectionPattern id="AbilityPattern_Base"/>
  <CDataCollectionPattern id="WeaponPattern_Base"/>
  <CDataCollectionUnit default="1" id="UnitBase"><Pattern value="UnitPattern_Base"/></CDataCollectionUnit>
  <CDataCollectionUnit default="1" id="AbilityBase"><Pattern value="AbilityPattern_Base"/></CDataCollectionUnit>
  <CDataCollectionUnit default="1" id="NoPatternBase"/>
  <CDataCollectionUnit default="1" id="MissingPatternBase"><Pattern value="DoesNotExist"/></CDataCollectionUnit>
  <CDataCollectionUnit default="1" id="WrongPatternBase"><Pattern value="WeaponPattern_Base"/></CDataCollectionUnit>
  <CDataCollectionUnit default="1" id="CycleA" parent="CycleB"/>
  <CDataCollectionUnit default="1" id="CycleB" parent="CycleA"/>
  <CUnit id="UnitRoot"/><CAbilEffectTarget id="AbilityRoot"/><CAbilEffectTarget id="DirectRoot"/><CUnit id="NoPatternRoot"/>
  <CAbilEffectTarget id="MissingPatternRoot"/><CAbilEffectTarget id="WrongPatternRoot"/><CUnit id="CycleRoot"/>
  <CUnit id="MissingParentRoot"/>
  <CDataCollectionUnit id="UnitRoot" parent="UnitBase"><EditorCategories value="DataGroup:Unit,ObjectType:Unit"/></CDataCollectionUnit>
  <CDataCollectionUnit id="AbilityRoot" parent="AbilityBase"><EditorCategories value="DataGroup:Ability,ObjectType:Other"/></CDataCollectionUnit>
  <CDataCollectionUnit id="DirectRoot"><Pattern value="AbilityPattern_Base"/><EditorCategories value="DataGroup:Ability,ObjectType:Other"/></CDataCollectionUnit>
  <CDataCollectionUnit id="NoPatternRoot" parent="NoPatternBase"><EditorCategories value="DataGroup:Unit,ObjectType:Unit"/></CDataCollectionUnit>
  <CDataCollectionUnit id="MissingPatternRoot" parent="MissingPatternBase"><EditorCategories value="DataGroup:Ability,ObjectType:Other"/></CDataCollectionUnit>
  <CDataCollectionUnit id="WrongPatternRoot" parent="WrongPatternBase"><EditorCategories value="DataGroup:Ability,ObjectType:Other"/></CDataCollectionUnit>
  <CDataCollectionUnit id="CycleRoot" parent="CycleA"><EditorCategories value="DataGroup:Unit,ObjectType:Unit"/></CDataCollectionUnit>
  <CDataCollectionUnit id="MissingParentRoot" parent="AbsentBase"><EditorCategories value="DataGroup:Unit,ObjectType:Unit"/></CDataCollectionUnit>
</Catalog>)xml")));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(analysis, DataCollectionMode::UnitAbilWeapon);
    const auto stateFor = [&](const QString &id) {
        const auto family = std::find_if(families.cbegin(), families.cend(), [&](const UnitFamily &value) { return value.rootId == id; });
        if (family == families.cend()) return DataCollectionPatternState::MissingParent;
        DataCollectionBuildRequest request; request.family = *family;
        return DataCollectionUnitBuilder().preview(analysis, request).patternState;
    };
    QCOMPARE(families.size(), 8);
    QCOMPARE(stateFor(QStringLiteral("UnitRoot")), DataCollectionPatternState::InheritedPattern);
    QCOMPARE(stateFor(QStringLiteral("AbilityRoot")), DataCollectionPatternState::InheritedPattern);
    QCOMPARE(stateFor(QStringLiteral("DirectRoot")), DataCollectionPatternState::DirectPattern);
    QCOMPARE(stateFor(QStringLiteral("NoPatternRoot")), DataCollectionPatternState::NoPatternRequired);
    QCOMPARE(stateFor(QStringLiteral("MissingPatternRoot")), DataCollectionPatternState::MissingReferencedPattern);
    QCOMPARE(stateFor(QStringLiteral("WrongPatternRoot")), DataCollectionPatternState::InvalidPatternForEntity);
    QCOMPARE(stateFor(QStringLiteral("CycleRoot")), DataCollectionPatternState::InheritanceCycle);
    QCOMPARE(stateFor(QStringLiteral("MissingParentRoot")), DataCollectionPatternState::MissingParent);
}

void CoreTests::dataCollectionRecognizesEvoSemanticPatternNames()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("EvoPatterns.xml")), QByteArrayLiteral(R"xml(
<Catalog>
  <CDataCollectionPattern id="SCBW_Unit">
    <Fields Reference="Actor,^ParamId^,UnitIcon"/>
    <Fields Reference="Unit,^ParamId^,LifeMax"/>
  </CDataCollectionPattern>
  <CDataCollectionPattern id="SCBW_Abil">
    <Fields Reference="Abil,^ParamId^,Cost.Vital[Energy]"/>
  </CDataCollectionPattern>
  <CDataCollectionPattern id="SCBW_Weapon">
    <Fields Reference="Weapon,^ParamId^,Range"/>
    <Fields Reference="Effect,^ParamId^@Damage,Amount"/>
  </CDataCollectionPattern>
  <CDataCollectionPattern id="SCBW_Weapon_Accumulator" parent="SCBW_Weapon">
    <Fields Reference="Accumulator,^ParamId^@Damage,Amount"/>
  </CDataCollectionPattern>

  <CDataCollectionUnit default="1" id="SCBWUnitTemplate"><Pattern value="SCBW_Unit"/></CDataCollectionUnit>
  <CDataCollectionAbil default="1" id="SCBWAbilTemplate"><Pattern value="SCBW_Abil"/></CDataCollectionAbil>
  <CDataCollectionAbil default="1" id="SCBWWeaponTemplate"><Pattern value="SCBW_Weapon"/></CDataCollectionAbil>

  <CUnit id="DragoonSCBW"/>
  <CAbilEffectTarget id="PsionicStormSCBW"/>
  <CWeaponLegacy id="DragoonSCBWWeapon"/>
  <CDataCollectionUnit id="DragoonSCBW" parent="SCBWUnitTemplate"><DataRecord Entry="Unit,DragoonSCBW"/></CDataCollectionUnit>
  <CDataCollectionAbil id="PsionicStormSCBW" parent="SCBWAbilTemplate"><DataRecord Entry="Abil,PsionicStormSCBW"/></CDataCollectionAbil>
  <CDataCollectionAbil id="DragoonSCBWWeapon" parent="SCBWWeaponTemplate">
    <DataRecord Entry="Weapon,DragoonSCBWWeapon"/>
    <Pattern value="SCBW_Weapon_Accumulator"/>
  </CDataCollectionAbil>
</Catalog>)xml")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(
        analysis, DataCollectionMode::UnitAbilWeapon);
    const auto previewFor = [&](const QString &id) {
        const auto family = std::find_if(families.cbegin(), families.cend(), [&](const UnitFamily &value) {
            return value.rootId == id;
        });
        if (family == families.cend())
            return DataCollectionPreviewReport{};
        DataCollectionBuildRequest request;
        request.family = *family;
        return DataCollectionUnitBuilder().preview(analysis, request, &families);
    };

    const DataCollectionPreviewReport unit = previewFor(QStringLiteral("DragoonSCBW"));
    QCOMPARE(unit.patternState, DataCollectionPatternState::InheritedPattern);
    QCOMPARE(unit.effectivePattern, QStringLiteral("SCBW_Unit"));
    const DataCollectionPreviewReport ability = previewFor(QStringLiteral("PsionicStormSCBW"));
    QCOMPARE(ability.patternState, DataCollectionPatternState::InheritedPattern);
    QCOMPARE(ability.effectivePattern, QStringLiteral("SCBW_Abil"));
    const DataCollectionPreviewReport weapon = previewFor(QStringLiteral("DragoonSCBWWeapon"));
    QCOMPARE(weapon.patternState, DataCollectionPatternState::DirectPattern);
    QCOMPARE(weapon.effectivePattern, QStringLiteral("SCBW_Weapon_Accumulator"));
}

void CoreTests::dataCollectionEntityRootsAndConflicts()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("Roots.xml")), QByteArrayLiteral(
        "<Catalog><CAbilEffectTarget id=\"zGrenade\" refs=\"GrenadeDamage\"/>"
        "<CEffectDamage id=\"GrenadeDamage\"/><CEffectDamage id=\"zGrenadeSimilarButUnlinked\"/>"
        "<CUpgrade id=\"zGrenadeUpgrade\"/><CUnit id=\"Collision\"/><CWeaponLegacy id=\"Collision\"/></Catalog>")));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(analysis, DataCollectionMode::UnitAbilWeapon);
    const auto grenade = std::find_if(families.cbegin(), families.cend(), [](const UnitFamily &family) { return family.rootId == QStringLiteral("zGrenade"); });
    QVERIFY(grenade != families.cend());
    QCOMPARE(grenade->entityType, DataCollectionEntityType::Ability);
    QVERIFY(std::any_of(grenade->objects.cbegin(), grenade->objects.cend(), [&](const UnitFamilyObject &object) {
        return analysis.nodes[object.nodeIndex].id == QStringLiteral("GrenadeDamage");
    }));
    QVERIFY(std::none_of(grenade->objects.cbegin(), grenade->objects.cend(), [&](const UnitFamilyObject &object) {
        return analysis.nodes[object.nodeIndex].id == QStringLiteral("zGrenadeSimilarButUnlinked");
    }));
    QVERIFY(std::none_of(families.cbegin(), families.cend(), [](const UnitFamily &family) { return family.rootId == QStringLiteral("zGrenadeUpgrade"); }));
    const int collisionCount = std::count_if(families.cbegin(), families.cend(), [](const UnitFamily &family) {
        return family.rootId == QStringLiteral("Collision") && family.rootTypeConflict;
    });
    QCOMPARE(collisionCount, 2);
    for (const UnitFamily &family : families) if (family.rootId == QStringLiteral("Collision")) {
        DataCollectionBuildRequest request; request.family = family;
        QVERIFY(!DataCollectionUnitBuilder().preview(analysis, request).valid);
    }
}

void CoreTests::gargantuaReferenceFixture()
{
    const QString basePath = QStringLiteral("C:/Users/Vladimir/Downloads/base.xml");
    const QString gargantuaPath = QStringLiteral("C:/Users/Vladimir/Downloads/Gargantua.xml");
    if (!QFileInfo::exists(basePath) || !QFileInfo::exists(gargantuaPath)) QSKIP("Reference XML fixtures are unavailable.");
    QTemporaryDir dir;
    for (const QString &source : {basePath, gargantuaPath}) {
        QFile input(source); QVERIFY(input.open(QIODevice::ReadOnly));
        QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QFileInfo(source).fileName()), input.readAll()));
    }
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(analysis, DataCollectionMode::UnitAbilWeapon);
    const auto familyFor = [&](const QString &id) {
        return std::find_if(families.cbegin(), families.cend(), [&](const UnitFamily &family) { return family.rootId == id; });
    };
    const auto unit = familyFor(QStringLiteral("Gargantua"));
    const auto ability = familyFor(QStringLiteral("Gargantua_Jump"));
    const auto weapon = familyFor(QStringLiteral("Gargantua_Weapon"));
    QVERIFY(unit != families.cend()); QVERIFY(ability != families.cend()); QVERIFY(weapon != families.cend());
    QCOMPARE(unit->entityType, DataCollectionEntityType::Unit);
    QCOMPARE(ability->entityType, DataCollectionEntityType::Ability);
    QCOMPARE(weapon->entityType, DataCollectionEntityType::Weapon);
    QCOMPARE(unit->recommendedParent, QStringLiteral("UnitGround"));
    QCOMPARE(ability->recommendedParent, QStringLiteral("AbilityMisssile"));
    QCOMPARE(weapon->recommendedParent, QStringLiteral("Weapon_Instant"));
    const auto contains = [&](const UnitFamily &family, const QString &id) {
        return std::any_of(family.objects.cbegin(), family.objects.cend(), [&](const UnitFamilyObject &object) {
            return analysis.nodes[object.nodeIndex].id == id;
        });
    };
    QVERIFY(!contains(*unit, QStringLiteral("Gargantua_Jump@Damage")));
    QVERIFY(!contains(*unit, QStringLiteral("Gargantua_Weapon@Damage")));
    QVERIFY(contains(*ability, QStringLiteral("Gargantua_Jump@Damage")));
    QVERIFY(contains(*weapon, QStringLiteral("Gargantua_Weapon@Damage")));
    qInfo().noquote() << QStringLiteral("Gargantua fixture: Unit=%1 records, Ability=%2 records, Weapon=%3 records")
                             .arg(unit->objects.size()).arg(ability->objects.size()).arg(weapon->objects.size());
    for (const UnitFamily *family : {&*unit, &*ability, &*weapon}) {
        DataCollectionBuildRequest request; request.family = *family;
        const DataCollectionPreviewReport preview = DataCollectionUnitBuilder().preview(analysis, request, &families);
        QCOMPARE(preview.patternState, DataCollectionPatternState::InheritedPattern);
        QVERIFY(preview.directPattern.isEmpty());
        QVERIFY(!preview.inheritedPattern.isEmpty());
    }
}

void CoreTests::gargantuaApplyFixture()
{
    const QString basePath = QStringLiteral("C:/Users/Vladimir/Downloads/base.xml");
    const QString gargantuaPath = QStringLiteral("C:/Users/Vladimir/Downloads/Gargantua.xml");
    if (!QFileInfo::exists(basePath) || !QFileInfo::exists(gargantuaPath)) QSKIP("Reference XML fixtures are unavailable.");
    QTemporaryDir dir;
    for (const QString &source : {basePath, gargantuaPath}) {
        QFile input(source); QVERIFY(input.open(QIODevice::ReadOnly));
        QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QFileInfo(source).fileName()), input.readAll()));
    }
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    for (const QString &root : {QStringLiteral("Gargantua"), QStringLiteral("Gargantua_Jump"), QStringLiteral("Gargantua_Weapon")}) {
        const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(analysis, DataCollectionMode::UnitAbilWeapon);
        const auto family = std::find_if(families.cbegin(), families.cend(), [&](const UnitFamily &value) { return value.rootId == root; });
        QVERIFY(family != families.cend());
        DataCollectionBuildRequest request; request.family = *family; request.requestedUnitId = root;
        const DataCollectionPreviewReport preview = DataCollectionUnitBuilder().preview(analysis, request, &families);
        qInfo().noquote() << root << "false positives:" << preview.falsePositiveAssociations.join(QStringLiteral(", "));
        const DataCollectionApplyResult applied = DataCollectionUnitBuilder().apply(analysis, request, dir.path(), {}, true, &families);
        QVERIFY2(applied.success, qPrintable(applied.error));
        QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    }
    const DataCollectionAuditSummary audit = auditDataCollections(analysis);
    QCOMPARE(audit.collections, 3);
    QCOMPARE(audit.unitCollections, 1);
    QCOMPARE(audit.abilityCollections, 1);
    QCOMPARE(audit.weaponCollections, 1);
    QCOMPARE(audit.unanchoredCollections, 0);
    QCOMPARE(audit.mixedRootCollections, 0);
    QCOMPARE(audit.missingPrimaryRecords, 0);
    QCOMPARE(audit.invalidCategories, 0);
    QCOMPARE(audit.inheritedPatterns, 3);
    QCOMPARE(audit.missingParents, 0);
    QCOMPARE(audit.brokenInheritance, 0);
    QFile output(QDir(dir.path()).absoluteFilePath(QStringLiteral("Gargantua.xml")));
    QVERIFY(output.open(QIODevice::ReadOnly));
    const QByteArray xml = output.readAll();
    QVERIFY(!xml.contains("Entry=\"\""));
    qInfo().noquote() << audit.reportText;
}

void CoreTests::zombieWorldUpdate3Audit()
{
    const QString archivePath = QStringLiteral("C:/Users/Vladimir/Downloads/sc2_DATA_HELPER/Zombie World Legacy Reborn.bak-20260624-235818.SC2Map");
    const QString updatePath = QStringLiteral("C:/Users/Vladimir/Downloads/Data1_3rezijmUPDTADE3.txt");
    if (!QFileInfo::exists(archivePath) || !QFileInfo::exists(updatePath)) QSKIP("Zombie World audit fixtures are unavailable.");
    Sc2Archive archive; QString error;
    QVERIFY2(archive.load(archivePath, &error), qPrintable(error));
    qInfo().noquote() << QStringLiteral("Zombie World archive: %1 total entries, %2 GameData XML entries: %3")
                             .arg(archive.totalEntriesCount()).arg(archive.gameDataXmlEntries().size())
                             .arg(archive.gameDataXmlEntries().join(QStringLiteral(", ")));
    qInfo().noquote() << QStringLiteral("Zombie World collection/listfile entries: %1")
                             .arg(archive.allEntries().filter(QRegularExpression(QStringLiteral("DataCollection|listfile"), QRegularExpression::CaseInsensitiveOption))
                                      .join(QStringLiteral(", ")));
    qInfo().noquote() << QStringLiteral("Zombie World document entries: %1")
                             .arg(archive.allEntries().filter(QRegularExpression(QStringLiteral("Document|Header|Info"), QRegularExpression::CaseInsensitiveOption))
                                      .join(QStringLiteral(", ")));
    QByteArray documentInfo;
    if (archive.readEntry(QStringLiteral("DocumentInfo"), &documentInfo, &error)) {
        QStringList dependencies;
        for (const QString &line : QString::fromUtf8(documentInfo).split(QRegularExpression(QStringLiteral("[\r\n]+"))))
            if (line.contains(QStringLiteral("depend"), Qt::CaseInsensitive)) dependencies << line.trimmed();
        qInfo().noquote() << QStringLiteral("Zombie World dependencies: %1").arg(dependencies.join(QStringLiteral(" | ")));
    }
    QTemporaryDir dir; QVERIFY(dir.isValid());
    for (const QString &entry : archive.gameDataXmlEntries()) {
        if (entry.endsWith(QStringLiteral("DataCollectionData.xml"), Qt::CaseInsensitive)) continue;
        QByteArray bytes; QVERIFY2(archive.readEntry(entry, &bytes, &error), qPrintable(error));
        QString relative = entry; relative.replace('\\', '/');
        const QString output = QDir(dir.path()).absoluteFilePath(relative);
        QVERIFY(QDir().mkpath(QFileInfo(output).absolutePath()));
        QVERIFY(writeTextFile(output, bytes));
    }
    QFile update(updatePath); QVERIFY(update.open(QIODevice::ReadOnly));
    const QString generated = QDir(dir.path()).absoluteFilePath(QStringLiteral("Generated/DataCollectionData.xml"));
    QVERIFY(QDir().mkpath(QFileInfo(generated).absolutePath()));
    QVERIFY(writeTextFile(generated, update.readAll()));
    FolderAnalyzer analyzer; AnalysisResult analysis;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    const DataCollectionAuditSummary audit = auditDataCollections(analysis);
    qInfo().noquote() << QStringLiteral("Zombie World UPDATE3 audit: %1 | Manual review: %2")
                             .arg(audit.reportText).arg(audit.manualReview.size());
    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(analysis, DataCollectionMode::UnitAbilWeapon);
    DataCollectionAliasMapper mapper;
    QSet<QString> expected, actual;
    int conflicts = 0, shared = 0;
    for (const UnitFamily &family : families) {
        if (family.rootTypeConflict) { ++conflicts; continue; }
        for (const UnitFamilyObject &object : family.objects) {
            if (object.role == UnitFamilyRole::ManualReview) { ++shared; continue; }
            const QString alias = mapper.aliasFor(analysis.nodes[object.nodeIndex], family.rootId, object.role);
            if (!alias.isEmpty()) expected.insert(alias);
        }
    }
    pugi::xml_document generatedDoc;
    QFile generatedFile(generated); QVERIFY(generatedFile.open(QIODevice::ReadOnly));
    const QByteArray generatedBytes = generatedFile.readAll();
    QVERIFY(generatedDoc.load_buffer(generatedBytes.constData(), size_t(generatedBytes.size())));
    for (pugi::xml_node collection : generatedDoc.child("Catalog").children())
        for (pugi::xml_node record : collection.children("DataRecord"))
            actual.insert(QString::fromUtf8(record.attribute("Entry").value()));
    QSet<QString> missing = expected; missing.subtract(actual);
    QSet<QString> extra = actual; extra.subtract(expected);
    qInfo().noquote() << QStringLiteral("Zombie World graph coverage: families=%1, conflicts=%2, shared/manual=%3, expected=%4, actual=%5, missing=%6, extra=%7")
                             .arg(families.size()).arg(conflicts).arg(shared).arg(expected.size()).arg(actual.size())
                             .arg(missing.size()).arg(extra.size());
    qInfo().noquote() << QStringLiteral("Missing sample: %1").arg(QStringList(missing.cbegin(), missing.cend()).mid(0, 30).join(QStringLiteral(", ")));
    qInfo().noquote() << QStringLiteral("Extra sample: %1").arg(QStringList(extra.cbegin(), extra.cend()).mid(0, 30).join(QStringLiteral(", ")));

    const QString appliedPath = QStringLiteral("C:/Users/Vladimir/Downloads/sc2_DATA_HELPER/Zombie World Legacy Reborn.SC2Map");
    if (QFileInfo::exists(appliedPath)) {
        Sc2Archive appliedArchive; QVERIFY2(appliedArchive.load(appliedPath, &error), qPrintable(error));
        const QStringList collectionEntries = appliedArchive.allEntries().filter(
            QRegularExpression(QStringLiteral("DataCollectionData\\.xml$"), QRegularExpression::CaseInsensitiveOption));
        QByteArray appliedListfile; QVERIFY2(appliedArchive.readEntry(QStringLiteral("(listfile)"), &appliedListfile, &error), qPrintable(error));
        qInfo().noquote() << QStringLiteral("Applied map collection entries: %1 | listed=%2")
                                 .arg(collectionEntries.join(QStringLiteral(", ")),
                                      QString::fromUtf8(appliedListfile).contains(QStringLiteral("DataCollectionData.xml"), Qt::CaseInsensitive)
                                          ? QStringLiteral("yes") : QStringLiteral("no"));
        QVERIFY(!collectionEntries.isEmpty());
        QVERIFY(QString::fromUtf8(appliedListfile).contains(QStringLiteral("DataCollectionData.xml"), Qt::CaseInsensitive));
        QByteArray appliedCollection;
        QVERIFY2(appliedArchive.readEntry(collectionEntries.front(), &appliedCollection, &error), qPrintable(error));
        pugi::xml_document appliedDocument;
        QVERIFY(appliedDocument.load_buffer(appliedCollection.constData(), size_t(appliedCollection.size())));
        int appliedCollections = 0;
        QSet<QString> appliedRecords;
        for (pugi::xml_node collection : appliedDocument.child("Catalog").children()) {
            ++appliedCollections;
            for (pugi::xml_node record : collection.children("DataRecord"))
                appliedRecords.insert(QString::fromUtf8(record.attribute("Entry").value()));
        }
        QCOMPARE(appliedCollections, audit.collections);
        QCOMPARE(appliedRecords, actual);
    }
}

void CoreTests::dataCollectionOffersSingleCustomUnit()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("UnitData.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog><CUnit id=\"LonelyCustomUnit\"><LifeMax value=\"125\"/></CUnit></Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(analysis);
    const auto family = std::find_if(families.cbegin(), families.cend(), [](const UnitFamily &value) {
        return value.rootId == QStringLiteral("LonelyCustomUnit");
    });
    QVERIFY(family != families.cend());
    QCOMPARE(family->objects.size(), 1);

    DataCollectionBuildRequest request;
    request.family = *family;
    const DataCollectionPreviewReport preview = DataCollectionUnitBuilder().preview(analysis, request);
    QVERIFY2(preview.valid, qPrintable(preview.warnings.join(QStringLiteral("; "))));
    QCOMPARE(preview.recordsToAdd, QStringList{QStringLiteral("Unit,LonelyCustomUnit")});
    QVERIFY(preview.generatedXml.contains(QStringLiteral("<CDataCollectionUnit id=\"LonelyCustomUnit\"")));
}

void CoreTests::dataCollectionUsesRootRaceAndFamilyCategories()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Gargantua.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CButton id=\"Gargantua\"/>"
        "<CActorUnit id=\"Gargantua\" unitName=\"Gargantua\"/>"
        "<CModel id=\"Gargantua\"/>"
        "<CUnit id=\"Gargantua\" race=\"Zerg\"><EditorCategories value=\"ObjectType:Unit,ObjectFamily:Campaign\"/></CUnit>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    const QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(analysis, DataCollectionMode::Unit);
    const auto family = std::find_if(families.cbegin(), families.cend(), [](const UnitFamily &value) {
        return value.rootId == QStringLiteral("Gargantua");
    });
    QVERIFY(family != families.cend());

    DataCollectionBuildRequest request;
    request.family = *family;
    const DataCollectionPreviewReport preview = DataCollectionUnitBuilder().preview(analysis, request);
    QVERIFY2(preview.valid, qPrintable(preview.warnings.join(QStringLiteral("; "))));
    QVERIFY(preview.generatedXml.contains(
        QStringLiteral("EditorCategories value=\"DataGroup:Unit,Race:Zerg,DataFamily:Campaign,ObjectType:Unit\"")));
    QVERIFY(preview.generatedXml.contains(QStringLiteral("DataRecord Entry=\"Unit,Gargantua\"")));
    QVERIFY(!preview.generatedXml.contains(QStringLiteral("Unit,Gargantua@Unit")));
}

void CoreTests::dataCollectionUpdatePreservesAndSorts()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Family.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog><CUnit id=\"Vassel@Unit\" refs=\"Vassel@Actor Vassel@Button\"/><CActorUnit id=\"Vassel@Actor\" unitName=\"Vassel@Unit\"/><CButton id=\"Vassel@Button\"/>"
        "<CDataCollectionUnit default=\"1\" id=\"CustomParent\"/>"
        "<CDataCollectionUnit id=\"OtherFamily\"><DataRecord Entry=\"Other,Untouched\" custom=\"yes\"/></CDataCollectionUnit>"
        "<CDataCollectionUnit id=\"Vassel\" parent=\"CustomParent\" custom=\"keep\"><EditorCategories value=\"DataGroup:Unit,ObjectType:Unit\"/><Metadata value=\"PreserveNode\"/>"
        "<DataRecord Entry=\"Actor,Vassel@Actor\" custom=\"preserve-attribute\"/><DataRecord Entry=\"Other,PreserveMe\"/><DataRecord Entry=\"Actor,Vassel@Actor\"/></CDataCollectionUnit></Catalog>")));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error; QVERIFY(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error));
    DataCollectionBuildRequest request; request.family = UnitFamilyDetector().detectCollectionFamilies(analysis, DataCollectionMode::Unit).front();
    request.parent = QStringLiteral("CustomParent"); request.editorCategories = QStringLiteral("DataGroup:Unit,ObjectType:Unit");
    DataCollectionUnitBuilder builder; const DataCollectionPreviewReport preview = builder.preview(analysis, request);
    QVERIFY(preview.existingCollection);
    QVERIFY(preview.existingRecordsPreserved.contains(QStringLiteral("Other,PreserveMe")));
    QVERIFY(preview.duplicateRecordsSkipped.contains(QStringLiteral("Actor,Vassel@Actor")));
    QCOMPARE(preview.generatedXml.count(QStringLiteral("Actor,Vassel@Actor")), 2);
    QVERIFY(preview.generatedXml.contains(QStringLiteral("Other,PreserveMe")));
    const DataCollectionApplyResult applied = builder.apply(analysis, request, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));
    QFile output(path); QVERIFY(output.open(QIODevice::ReadOnly)); const QString xml = QString::fromUtf8(output.readAll());
    QCOMPARE(xml.count(QStringLiteral("Actor,Vassel@Actor")), 2);
    QCOMPARE(xml.count(QStringLiteral("Other,PreserveMe")), 1);
    QVERIFY(xml.contains(QStringLiteral("parent=\"CustomParent\"")));
    QVERIFY(xml.contains(QStringLiteral("value=\"DataGroup:Unit,ObjectType:Unit\"")));
    QVERIFY(xml.contains(QStringLiteral("id=\"OtherFamily\"")));
    QVERIFY(xml.contains(QStringLiteral("Entry=\"Other,Untouched\" custom=\"yes\"")));
    QVERIFY(xml.contains(QStringLiteral("custom=\"keep\"")));
    QVERIFY(xml.contains(QStringLiteral("Metadata value=\"PreserveNode\"")));
    QVERIFY(xml.contains(QStringLiteral("custom=\"preserve-attribute\"")));
    QVERIFY(xml.indexOf(QStringLiteral("Button,Vassel@Button")) < xml.indexOf(QStringLiteral("Unit,Vassel@Unit")));
}

void CoreTests::dataCollectionRollback()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Family.xml"));
    const QByteArray original = QByteArrayLiteral("<Catalog><CUnit id=\"Vassel@Unit\" refs=\"Vassel@Actor\"/><CActorUnit id=\"Vassel@Actor\" unitName=\"Vassel@Unit\"/></Catalog>");
    QVERIFY(writeTextFile(path, original));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error; QVERIFY(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error));
    DataCollectionBuildRequest request; request.family = UnitFamilyDetector().detectCollectionFamilies(analysis).front();
    DataCollectionUnitBuilder builder; builder.setFailureInjectionStep(QStringLiteral("after-commit"));
    const DataCollectionApplyResult applied = builder.apply(analysis, request, dir.path(), {});
    QVERIFY(!applied.success);
    QFile restored(path); QVERIFY(restored.open(QIODevice::ReadOnly)); QCOMPARE(restored.readAll(), original);
    QVERIFY(!QFileInfo::exists(QDir(dir.path()).absoluteFilePath(QStringLiteral("DataCollectionData.xml"))));
    QVERIFY(!QFileInfo::exists(QDir(dir.path()).absoluteFilePath(QStringLiteral("(listfile)"))));
}

void CoreTests::autoCollectionSurvivesOptimizationBatch()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Batch.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CDataCollectionPattern id=\"UnitPattern_Base\"/>"
        "<CDataCollectionPattern id=\"AbilityPattern_Base\"/>"
        "<CDataCollectionPattern id=\"WeaponPattern_Base\"/>"
        "<CDataCollectionUnit id=\"UnitTemplate\" default=\"1\"/>"
        "<CUnit id=\"UnitTemplate\" default=\"1\"/>"
        "<CDataCollectionAbil id=\"AbilityTemplate\" default=\"1\"/>"
        "<CAbilEffectTarget id=\"AbilityTemplate\" default=\"1\"/>"
        "<CDataCollectionWeapon id=\"WeaponTemplate\" default=\"1\"/>"
        "<CWeaponLegacy id=\"WeaponTemplate\" default=\"1\"/>"
        "<CUnit id=\"BatchUnit\" parent=\"UnitTemplate\" refs=\"BatchActor BatchAbility BatchWeapon BatchBehavior\"/>"
        "<CActorUnit id=\"BatchActor\" refs=\"BatchModel DuplicateDamageB\"><Model value=\"BatchModel\"/></CActorUnit>"
        "<CModel id=\"BatchModel\"/>"
        "<CAbilEffectTarget id=\"BatchAbility\" parent=\"AbilityTemplate\" refs=\"BatchButton DuplicateDamageB BatchBehavior\"/>"
        "<CButton id=\"BatchButton\"/>"
        "<CWeaponLegacy id=\"BatchWeapon\" parent=\"WeaponTemplate\" refs=\"DuplicateDamageB\"/>"
        "<CEffectDamage id=\"DuplicateDamageA\"><Amount value=\"10\"/></CEffectDamage>"
        "<CEffectDamage id=\"DuplicateDamageB\"><Amount value=\"10\"/></CEffectDamage>"
        "<CBehaviorBuff id=\"BatchBehavior\"><Face value=\"BatchButton\"/></CBehaviorBuff>"
        "<CAbilEffectTarget id=\"DeadAbility\" refs=\"DeadEffect\"/>"
        "<CEffectDamage id=\"DeadEffect\"/>"
        "<CDataCollectionUnit id=\"BatchUnit\" parent=\"UnitTemplate\">"
        "<Pattern value=\"UnitPattern_Base\"/>"
        "<EditorNote value=\"KeepMe\"/>"
        "<DataRecord Entry=\"Unit,BatchUnit\"/>"
        "<DataRecord Entry=\"Effect,LegacyManual\"/>"
        "</CDataCollectionUnit>"
        "</Catalog>")));

    auto analyzeInto = [&](AnalysisResult &target) {
        FolderAnalyzer analyzer;
        AnalysisResult result;
        QString error;
        QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &result, &error), qPrintable(error));
        target = result;
    };
    auto nodeById = [](const AnalysisResult &analysis, const QString &id) -> const DataNode * {
        for (const DataNode &node : analysis.nodes) {
            if (node.id == id)
                return &node;
        }
        return nullptr;
    };
    auto nodeIndexById = [](const AnalysisResult &analysis, const QString &id) {
        for (int index = 0; index < analysis.nodes.size(); ++index) {
            if (analysis.nodes.at(index).id == id)
                return index;
        }
        return -1;
    };
    auto readAllXml = [&](QString &combined) {
        combined.clear();
        const QFileInfoList files = QDir(dir.path()).entryInfoList({QStringLiteral("*.xml")}, QDir::Files, QDir::Name);
        for (const QFileInfo &fileInfo : files) {
            QFile file(fileInfo.absoluteFilePath());
            QVERIFY(file.open(QIODevice::ReadOnly));
            combined += QString::fromUtf8(file.readAll());
        }
    };

    AnalysisResult analysis;
    analyzeInto(analysis);
    QVector<int> removeRows;
    removeRows.append(nodeIndexById(analysis, QStringLiteral("DeadAbility")));
    removeRows.append(nodeIndexById(analysis, QStringLiteral("DeadEffect")));
    QVERIFY(removeRows[0] >= 0);
    QVERIFY(removeRows[1] >= 0);
    QString backupFolder;
    QString error;
    QStringList changedFiles;
    int removedNodes = 0;
    int skippedNodes = 0;
    QVERIFY2(FolderAnalyzer().applySelectedChanges(analysis,
                                                   removeRows,
                                                   dir.path(),
                                                   {},
                                                   &backupFolder,
                                                   &error,
                                                   &changedFiles,
                                                   &removedNodes,
                                                   &skippedNodes),
             qPrintable(error));
    QCOMPARE(changedFiles.size(), 1);
    QCOMPARE(removedNodes, 2);
    QCOMPARE(skippedNodes, 0);

    analyzeInto(analysis);
    QVERIFY(!nodeById(analysis, QStringLiteral("DeadAbility")));
    QVERIFY(!nodeById(analysis, QStringLiteral("DeadEffect")));

    const int duplicateA = nodeIndexById(analysis, QStringLiteral("DuplicateDamageA"));
    const int duplicateB = nodeIndexById(analysis, QStringLiteral("DuplicateDamageB"));
    QVERIFY(duplicateA >= 0);
    QVERIFY(duplicateB >= 0);
    MergeRequest mergeRequest;
    mergeRequest.keepNodeIndex = duplicateA;
    mergeRequest.removeNodeIndices = {duplicateB};
    const MergeApplyResult merged = MergeService().apply(analysis, mergeRequest, dir.path(), {});
    QVERIFY2(merged.success, qPrintable(merged.error));
    QVERIFY(merged.nodesDeleted >= 1);

    analyzeInto(analysis);
    QVERIFY(nodeById(analysis, QStringLiteral("DuplicateDamageA")));
    QVERIFY(!nodeById(analysis, QStringLiteral("DuplicateDamageB")));
    const DataNode *weaponAfterMerge = nodeById(analysis, QStringLiteral("BatchWeapon"));
    QVERIFY(weaponAfterMerge);
    QVERIFY(weaponAfterMerge->referencedIds.contains(QStringLiteral("DuplicateDamageA")));
    QVERIFY(!weaponAfterMerge->referencedIds.contains(QStringLiteral("DuplicateDamageB")));

    const int unitBeforeRename = nodeIndexById(analysis, QStringLiteral("BatchUnit"));
    QVERIFY(unitBeforeRename >= 0);
    RenamePlan renamePlan;
    renamePlan.valid = true;
    RenamePlanItem renameItem;
    renameItem.nodeIndex = unitBeforeRename;
    renameItem.oldId = QStringLiteral("BatchUnit");
    renameItem.newId = QStringLiteral("BatchRenamed");
    renamePlan.items.append(renameItem);
    const RenameApplyResult renamed = ReferenceRenamer().apply(analysis, renamePlan, dir.path(), {});
    QVERIFY2(renamed.success, qPrintable(renamed.error));

    analyzeInto(analysis);
    QVERIFY(!nodeById(analysis, QStringLiteral("BatchUnit")));
    QVERIFY(nodeById(analysis, QStringLiteral("BatchRenamed")));

    const QVector<QString> roots = {
        QStringLiteral("BatchRenamed"),
        QStringLiteral("BatchAbility"),
        QStringLiteral("BatchWeapon"),
    };
    for (const QString &rootId : roots) {
        QVector<UnitFamily> families = UnitFamilyDetector().detectCollectionFamilies(analysis, DataCollectionMode::UnitAbilWeapon);
        auto it = std::find_if(families.begin(), families.end(), [&](const UnitFamily &family) {
            return family.rootId == rootId;
        });
        QVERIFY2(it != families.end(), qPrintable(rootId));
        DataCollectionBuildRequest request;
        request.family = *it;
        const DataCollectionApplyResult applied = DataCollectionUnitBuilder().apply(analysis, request, dir.path(), {}, true, &families);
        QVERIFY2(applied.success, qPrintable(applied.error));
        analyzeInto(analysis);
    }

    const DataCollectionAuditSummary audit = auditDataCollections(analysis);
    QCOMPARE(audit.missingPrimaryRecords, 0);
    QCOMPARE(audit.mixedRootCollections, 0);
    QCOMPARE(audit.rootTypeConflicts, 0);

    QString xml;
    readAllXml(xml);
    QVERIFY(xml.contains(QStringLiteral("EditorNote value=\"KeepMe\"")));
    QVERIFY(xml.contains(QStringLiteral("Entry=\"Effect,LegacyManual\"")));
    QCOMPARE(xml.count(QStringLiteral("Entry=\"Unit,BatchRenamed\"")), 1);
    QCOMPARE(xml.count(QStringLiteral("Entry=\"Abil,BatchAbility\"")), 1);
    QCOMPARE(xml.count(QStringLiteral("Entry=\"Weapon,BatchWeapon\"")), 1);
    QCOMPARE(xml.count(QStringLiteral("Entry=\"Effect,DuplicateDamageA\"")), 1);
    QVERIFY(!xml.contains(QStringLiteral("Entry=\"Effect,DuplicateDamageB\"")));
}

void CoreTests::unitFamilyDetectionAndStandardPlanning()
{
    QTemporaryDir dir;
    const QByteArray xml = QByteArrayLiteral(
        "<Catalog>"
        "<CUnit id=\"Vassel\"><AbilArray Link=\"AbilityVassel\"/><EffectArray value=\"EffectVassel\"/></CUnit>"
        "<CActorUnit id=\"ActorVassel\" unitName=\"Vassel\"><Model value=\"ModelVassel\"/><SoundArray value=\"AttackVassel\"/></CActorUnit>"
        "<CAbilEffectTarget id=\"AbilityVassel\"><CmdButtonArray DefaultButtonFace=\"ButtonVassel\"/></CAbilEffectTarget>"
        "<CButton id=\"ButtonVassel\"/>"
        "<CModel id=\"ModelVassel\"/>"
        "<CSound id=\"AttackVassel\"/>"
        "<CEffect id=\"EffectVassel\"/>"
        "</Catalog>");
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("Family.xml")), xml));
    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    UnitFamilyDetector detector;
    const QVector<UnitFamily> families = detector.detect(analysis);
    QCOMPARE(families.size(), 1);
    const UnitFamily &family = families.front();
    QCOMPARE(family.rootId, QStringLiteral("Vassel"));
    QHash<QString, UnitFamilyObject> objects;
    for (const UnitFamilyObject &object : family.objects) objects.insert(analysis.nodes[object.nodeIndex].id, object);
    QCOMPARE(objects[QStringLiteral("Vassel")].role, UnitFamilyRole::Unit);
    QCOMPARE(objects[QStringLiteral("ActorVassel")].role, UnitFamilyRole::Actor);
    QCOMPARE(objects[QStringLiteral("ActorVassel")].confidence, QStringLiteral("High"));
    QCOMPARE(objects[QStringLiteral("AbilityVassel")].role, UnitFamilyRole::Ability);
    QCOMPARE(objects[QStringLiteral("ButtonVassel")].role, UnitFamilyRole::Button);
    QCOMPARE(objects[QStringLiteral("ModelVassel")].role, UnitFamilyRole::Model);
    QCOMPARE(objects[QStringLiteral("AttackVassel")].role, UnitFamilyRole::Attack);
    QCOMPARE(objects[QStringLiteral("EffectVassel")].role, UnitFamilyRole::Effect);

    StandardNamePlanner planner;
    const RenamePlan plan = planner.plan(analysis, family, QStringLiteral("Vassel"));
    QHash<QString, QString> proposals;
    for (const RenamePlanItem &item : plan.items) proposals.insert(item.oldId, item.newId);
    QVERIFY(!proposals.contains(QStringLiteral("Vassel")));
    QCOMPARE(proposals[QStringLiteral("ActorVassel")], QStringLiteral("Vassel"));
    QCOMPARE(proposals[QStringLiteral("AbilityVassel")], QStringLiteral("Vassel@Ability"));
    QCOMPARE(proposals[QStringLiteral("ButtonVassel")], QStringLiteral("Vassel@Button"));
    QCOMPARE(proposals[QStringLiteral("ModelVassel")], QStringLiteral("Vassel@Model"));
    QCOMPARE(proposals[QStringLiteral("AttackVassel")], QStringLiteral("Vassel@Attack"));
    QCOMPARE(proposals[QStringLiteral("EffectVassel")], QStringLiteral("Vassel@Effect"));
    QVERIFY(plan.manualReview.isEmpty());
}

void CoreTests::renamePlannerStandardizesOwnedCustomCatalogTypes()
{
    AnalysisResult analysis;
    DataNode root;
    root.elementName = QStringLiteral("CAbilEffectTarget");
    root.id = QStringLiteral("MyCustomAbility");
    analysis.nodes.append(root);
    DataNode custom;
    custom.elementName = QStringLiteral("CAccumulatorConstant");
    custom.id = QStringLiteral("LegacyAccumulator");
    analysis.nodes.append(custom);

    UnitFamily family;
    family.rootId = QStringLiteral("MyCustomAbility");
    family.rootNodeIndex = 0;
    family.entityType = DataCollectionEntityType::Ability;
    family.strictOwnership = true;
    family.objects.append({0, UnitFamilyRole::Ability, QStringLiteral("High"), QStringLiteral("root")});
    family.objects.append({1, UnitFamilyRole::Other, QStringLiteral("High"), QStringLiteral("unique graph owner")});

    const RenamePlan plan = StandardNamePlanner().plan(analysis, family, QStringLiteral("MyCustomAbility"));
    QVERIFY2(plan.valid, qPrintable(plan.conflicts.join(QStringLiteral("; "))));
    QCOMPARE(plan.items.size(), 1);
    QCOMPARE(plan.items.front().oldId, QStringLiteral("LegacyAccumulator"));
    QCOMPARE(plan.items.front().newId, QStringLiteral("MyCustomAbility@AccumulatorConstant"));
}

void CoreTests::renamePlannerBlocksConflicts()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("Conflict.xml")), QByteArrayLiteral(
        "<Catalog><CUnit id=\"Vassel\" a=\"ActorVassel\" b=\"ButtonVassel\" c=\"VasselButtonAlt\"/>"
        "<CActorUnit id=\"ActorVassel\" unitName=\"Vassel\"/><CActorUnit id=\"Vassel\"/>"
        "<CButton id=\"ButtonVassel\"/><CButton id=\"VasselButtonAlt\"/></Catalog>")));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error));
    const UnitFamily family = UnitFamilyDetector().detect(analysis).front();
    const RenamePlan plan = StandardNamePlanner().plan(analysis, family, QStringLiteral("Vassel"));
    QVERIFY(!plan.valid);
    QVERIFY(!plan.conflicts.isEmpty());
    bool targetConflict = false;
    for (const QString &conflict : plan.conflicts) {
        targetConflict |= conflict.contains(QStringLiteral("already exists"));
    }
    QVERIFY(targetConflict);
    const RenamePlan atPlan = StandardNamePlanner().plan(analysis, family, QStringLiteral("Vassel@Alias"));
    QVERIFY(!atPlan.valid);
}

void CoreTests::renamePlannerSkipsDependencyCatalogObjects()
{
    AnalysisResult analysis;
    DataNode node;
    node.sourceFile = QStringLiteral("Mods/Liberty.SC2Mod/GameData/UnitData.xml");
    node.elementName = QStringLiteral("CUnit");
    node.id = QStringLiteral("Marine");
    analysis.nodes.append(node);

    UnitFamily family;
    family.rootId = QStringLiteral("Marine");
    family.rootNodeIndex = 0;
    UnitFamilyObject object;
    object.nodeIndex = 0;
    object.role = UnitFamilyRole::Unit;
    object.confidence = QStringLiteral("High");
    object.reason = QStringLiteral("fixture");
    family.objects.append(object);

    const RenamePlan plan = StandardNamePlanner().plan(analysis, family, QStringLiteral("MarineCustom"));
    QVERIFY(plan.items.isEmpty());
    QCOMPARE(plan.manualReview.size(), 1);
    QVERIFY(plan.manualReview.front().reason.contains(QStringLiteral("protected standard/dependency")));
    QVERIFY(!plan.valid);
}

void CoreTests::renamePlannerSkipsActorUnitsOutsideFamilyScope()
{
    AnalysisResult analysis;
    DataNode root;
    root.elementName = QStringLiteral("CUnit");
    root.id = QStringLiteral("Rofius");
    analysis.nodes.append(root);

    DataNode emptyScopedActor;
    emptyScopedActor.elementName = QStringLiteral("CActorUnit");
    emptyScopedActor.id = QStringLiteral("Probe");
    emptyScopedActor.attributes.insert(QStringLiteral("unitName"), QString());
    analysis.nodes.append(emptyScopedActor);

    DataNode foreignScopedActor;
    foreignScopedActor.elementName = QStringLiteral("CActorUnit");
    foreignScopedActor.id = QStringLiteral("ForeignProbe");
    foreignScopedActor.attributes.insert(QStringLiteral("unitName"), QStringLiteral("Probe"));
    analysis.nodes.append(foreignScopedActor);

    UnitFamily family;
    family.rootId = QStringLiteral("Rofius");
    family.rootNodeIndex = 0;
    family.objects.append({0, UnitFamilyRole::Unit, QStringLiteral("High"), QStringLiteral("Root CUnit")});
    family.objects.append({1, UnitFamilyRole::Actor, QStringLiteral("High"), QStringLiteral("fixture")});
    family.objects.append({2, UnitFamilyRole::Actor, QStringLiteral("High"), QStringLiteral("fixture")});

    const RenamePlan plan = StandardNamePlanner().plan(analysis, family, QStringLiteral("Rofius"));
    QSet<QString> renamedIds;
    for (const RenamePlanItem &item : plan.items)
        renamedIds.insert(item.oldId);
    QVERIFY(!renamedIds.contains(QStringLiteral("Probe")));
    QVERIFY(!renamedIds.contains(QStringLiteral("ForeignProbe")));

    bool sawActorScopeReason = false;
    for (const UnitFamilyObject &object : plan.manualReview)
        sawActorScopeReason = sawActorScopeReason || object.reason.contains(QStringLiteral("actor unitName"));
    QVERIFY(sawActorScopeReason);
}

void CoreTests::catalogEnumRepairFixesLegacyRenameDamage()
{
    QByteArray xml = QByteArrayLiteral(
        "<Catalog>"
        "<CActorUnit id=\"Actor\"><StatusColors index=\"Marine2@Requirement4\" value=\"255,255,255\"/>"
        "<VitalColors index=\"Marine2@Requirement4\" value=\"255,255,255\"/>"
        "<VitalNames index=\"Marine2@Requirement4\" value=\"Shield\"/></CActorUnit>"
        "<CBehaviorBuff id=\"Buff\"><Modification><VitalMaxArray index=\"Marine2@Requirement4\" value=\"1\"/>"
        "<VitalRegenArray index=\"Marine2@Requirement4\" value=\"1\"/></Modification></CBehaviorBuff>"
        "<CActorUnit id=\"Filters\"><TargetFilters value=\"Marine2@Behavior10;Ground\"/>"
        "<On Terms=\"AnimDone Marine2@Behavior4\" Send=\"Create Marine2@Behavior4\"/></CActorUnit>"
        "<CSound id=\"Snd\" parent=\"Marine2@Behavior4\"/>"
        "<AlliedPushPriority value=\"-12\"/>"
        "</Catalog>");
    int changes = 0;
    QString error;
    QVERIFY2(sc2dh::repairKnownCatalogEnumDamage(&xml, &changes, &error), qPrintable(error));
    QVERIFY(changes >= 8);
    const QString repaired = QString::fromUtf8(xml);
    QVERIFY(!repaired.contains(QStringLiteral("Marine2@Requirement4")));
    QVERIFY(!repaired.contains(QStringLiteral("Marine2@Behavior10")));
    QVERIFY(!repaired.contains(QStringLiteral("Marine2@Behavior4")));
    QVERIFY(repaired.contains(QStringLiteral("StatusColors index=\"Shields\"")));
    QVERIFY(repaired.contains(QStringLiteral("VitalColors index=\"Shields\"")));
    QVERIFY(repaired.contains(QStringLiteral("VitalNames index=\"Shields\"")));
    QVERIFY(repaired.contains(QStringLiteral("VitalMaxArray index=\"Shields\"")));
    QVERIFY(repaired.contains(QStringLiteral("VitalRegenArray index=\"Shields\"")));
    QVERIFY(repaired.contains(QStringLiteral("TargetFilters value=\"Dead;Ground\"")));
    QVERIFY(repaired.contains(QStringLiteral("Terms=\"AnimDone Death\"")));
    QVERIFY(repaired.contains(QStringLiteral("Send=\"Create Death\"")));
    QVERIFY(repaired.contains(QStringLiteral("parent=\"Death\"")));
    QVERIFY(repaired.contains(QStringLiteral("AlliedPushPriority value=\"0\"")));
}

void CoreTests::reservedCatalogFilterTokensAreNotReferences()
{
    QTemporaryDir dir;
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("Filters.xml")), QByteArrayLiteral(
        "<Catalog><CBehaviorBuff id=\"Hidden\"/>"
        "<CWeapon id=\"Gun\"><TargetFilters value=\"Visible;Player,Ally,Hidden,Invulnerable\"/></CWeapon></Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    bool sawGun = false;
    for (const DataNode &node : analysis.nodes) {
        if (node.id == QStringLiteral("Gun")) {
            sawGun = true;
            QVERIFY(!node.referencedIds.contains(QStringLiteral("Hidden")));
        }
    }
    QVERIFY(sawGun);
}

void CoreTests::referenceRenamePreviewAndApply()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Family.xml"));
    const QByteArray original = QByteArrayLiteral(
        "<Catalog><CUnit id=\"Vassel\"/>"
        "<CActorUnit id=\"ActorVassel\" unitName=\"Vassel\">"
        "<On Terms=\"UnitBirth.Vassel\" Send=\"Create ActorVassel\"/>"
        "<On Terms=\"UnitBirth.Vassel\" Send=\"Create ActorVassel\"/>"
        "<On Terms=\"UnitBirth.Vassel\" Send=\"Create ActorVassel\"/>"
        "<On Terms=\"UnitBirth.Vassel\" Send=\"Create ActorVasselExtra\"/></CActorUnit>"
        "</Catalog>");
    QVERIFY(writeTextFile(path, original));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error));
    const UnitFamily family = UnitFamilyDetector().detect(analysis).front();
    const RenamePlan plan = StandardNamePlanner().plan(analysis, family, QStringLiteral("Vessel"));
    QVERIFY(plan.valid);
    ReferenceRenamer renamer;
    const RenamePreviewReport preview = renamer.preview(analysis, plan);
    QVERIFY2(preview.valid, qPrintable(preview.conflicts.join(QStringLiteral("; "))));
    QVERIFY(preview.referencesUpdated >= 6);
    QFile unchanged(path); QVERIFY(unchanged.open(QIODevice::ReadOnly)); QCOMPARE(unchanged.readAll(), original); unchanged.close();
    const RenameApplyResult applied = renamer.apply(analysis, plan, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));
    QVERIFY(QFileInfo(applied.backupFolder).exists());
    QFile rewritten(path); QVERIFY(rewritten.open(QIODevice::ReadOnly));
    const QString output = QString::fromUtf8(rewritten.readAll());
    QVERIFY(output.contains(QStringLiteral("id=\"Vessel\"")));
    QCOMPARE(output.count(QStringLiteral("id=\"Vessel\"")), 2);
    QVERIFY(output.contains(QStringLiteral("unitName=\"Vessel\"")));
    QVERIFY(output.contains(QStringLiteral("Send=\"Create ActorVasselExtra\"")));
    QVERIFY(output.contains(QStringLiteral("Terms=\"UnitBirth.Vessel\"")));
    QVERIFY(output.contains(QStringLiteral("Send=\"Create Vessel\"")));
}

void CoreTests::referenceRenameRewritesSafeTextReferences()
{
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("GameData")));
    const QString xmlPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/UnitData.xml"));
    const QString scriptPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("MapScript.galaxy"));
    const QString objectsPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Objects"));
    QVERIFY(writeTextFile(xmlPath, QByteArrayLiteral("<Catalog><CUnit id=\"OldUnit\"/></Catalog>")));
    QVERIFY(writeTextFile(scriptPath, QByteArrayLiteral("void Init(){ UnitCreate(1, \"OldUnit\", 0, 1, Point(0,0), 0); string b = \"OldUnitExtra\"; }\n")));
    QVERIFY(writeTextFile(objectsPath, QByteArrayLiteral("ObjectUnit { Type=\"OldUnit\" Position={0,0,0} } // OldUnit remains a comment\n")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    int unitIndex = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        if (analysis.nodes[i].elementName == QStringLiteral("CUnit") && analysis.nodes[i].id == QStringLiteral("OldUnit"))
            unitIndex = i;
    }
    QVERIFY(unitIndex >= 0);

    RenamePlan plan;
    plan.valid = true;
    RenamePlanItem item;
    item.nodeIndex = unitIndex;
    item.oldId = QStringLiteral("OldUnit");
    item.newId = QStringLiteral("NewUnit");
    item.role = UnitFamilyRole::Unit;
    item.selected = true;
    plan.items << item;

    const RenamePreviewReport preview = ReferenceRenamer().preview(analysis, plan);
    QVERIFY2(preview.valid, qPrintable(preview.conflicts.join(QStringLiteral("; "))));
    QVERIFY(preview.referencesUpdated >= 2);

    const RenameApplyResult applied = ReferenceRenamer().apply(analysis, plan, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));
    QVERIFY(applied.changedFiles.contains(QStringLiteral("MapScript.galaxy")));
    QVERIFY(applied.changedFiles.contains(QStringLiteral("Objects")));

    QFile rewrittenScript(scriptPath);
    QVERIFY(rewrittenScript.open(QIODevice::ReadOnly));
    const QString script = QString::fromUtf8(rewrittenScript.readAll());
    QVERIFY(script.contains(QStringLiteral("\"NewUnit\"")));
    QVERIFY(script.contains(QStringLiteral("\"OldUnitExtra\"")));
    QVERIFY(!script.contains(QStringLiteral("\"OldUnit\"")));

    QFile rewrittenObjects(objectsPath);
    QVERIFY(rewrittenObjects.open(QIODevice::ReadOnly));
    const QString objects = QString::fromUtf8(rewrittenObjects.readAll());
    QVERIFY(objects.contains(QStringLiteral("Type=\"NewUnit\"")));
    QVERIFY(objects.contains(QStringLiteral("// OldUnit remains a comment")));

    QFile rewrittenXml(xmlPath);
    QVERIFY(rewrittenXml.open(QIODevice::ReadOnly));
    QVERIFY(QString::fromUtf8(rewrittenXml.readAll()).contains(QStringLiteral("id=\"NewUnit\"")));
}

void CoreTests::objectsUnclassifiedTokenBlocksRename()
{
    QTemporaryDir dir; QVERIFY(dir.isValid());
    const QString xmlPath=QDir(dir.path()).filePath(QStringLiteral("UnitData.xml"));
    const QString objectsPath=QDir(dir.path()).filePath(QStringLiteral("Objects"));
    QVERIFY(writeTextFile(xmlPath,QByteArrayLiteral("<Catalog><CUnit id=\"OldUnit\"/></Catalog>")));
    const QByteArray original=QByteArrayLiteral("ObjectUnit { Type=\"OldUnit\" Name=\"OldUnit\" }\n");
    QVERIFY(writeTextFile(objectsPath,original));
    AnalysisResult analysis;QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    RenamePlan plan;plan.valid=true;
    RenamePlanItem item;item.nodeIndex=0;item.oldId=QStringLiteral("OldUnit");
    item.newId=QStringLiteral("NewUnit");item.role=UnitFamilyRole::Unit;item.selected=true;
    plan.items << item;
    const auto preview=ReferenceRenamer().preview(analysis,plan);
    QVERIFY(!preview.valid);
    const auto applied=ReferenceRenamer().apply(analysis,plan,dir.path(),{});
    QVERIFY(!applied.success);
    QFile objects(objectsPath);QVERIFY(objects.open(QIODevice::ReadOnly));
    QCOMPARE(objects.readAll(),original);

    for(const QString &unsupported:{QStringLiteral("ObjectUnit { Type=OldUnit.Extra }"),
                                    QStringLiteral("<PlacedObjects><ObjectUnit Type=\"OldUnit\"/></PlacedObjects>")}) {
        QString output,issue;int count=0;
        QVERIFY(!sc2dh::objects::rewrite(unsupported,{QStringLiteral("OldUnit")},
            [](const QString &,const QString &) {return QStringLiteral("NewUnit");},
            &output,&count,&issue));
        QCOMPARE(output,unsupported);
        QCOMPARE(count,0);
        QVERIFY(!issue.isEmpty());
    }
}

void CoreTests::referenceRenameRewritesDeclaredAlertLink()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Alerts.xml"));
    const QByteArray original = QByteArrayLiteral(
        "<Catalog>"
        "<CAlert id=\"OldAlert\"/>"
        "<CAbilArmMagazine id=\"Consumer\"><Alert value=\"OldAlert\"/></CAbilArmMagazine>"
        "</Catalog>");
    QVERIFY(writeTextFile(path, original));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    int alertIndex = -1;
    for (int index = 0; index < analysis.nodes.size(); ++index) {
        if (analysis.nodes.at(index).elementName == QStringLiteral("CAlert")
            && analysis.nodes.at(index).id == QStringLiteral("OldAlert")) {
            alertIndex = index;
            break;
        }
    }
    QVERIFY(alertIndex >= 0);

    RenamePlan plan;
    plan.valid = true;
    RenamePlanItem item;
    item.nodeIndex = alertIndex;
    item.oldId = QStringLiteral("OldAlert");
    item.newId = QStringLiteral("NewAlert");
    item.selected = true;
    plan.items << item;

    const RenamePreviewReport preview = ReferenceRenamer().preview(analysis, plan);
    QVERIFY2(preview.valid,qPrintable(preview.conflicts.join(QStringLiteral("\n"))));
    const RenameApplyResult applied = ReferenceRenamer().apply(analysis, plan, dir.path(), {});
    QVERIFY2(applied.success,qPrintable(applied.error));
    QFile changed(path); QVERIFY(changed.open(QIODevice::ReadOnly)); const auto output=changed.readAll();
    QVERIFY(output.contains("CAlert id=\"NewAlert\""));
    QVERIFY(output.contains("<Alert value=\"NewAlert\""));
    QVERIFY(!output.contains("OldAlert"));
}

void CoreTests::referenceRenameBlocksBinaryReferences()
{
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("GameData")));
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("Assets")));
    const QString xmlPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/UnitData.xml"));
    const QString binaryPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Assets/Model.m3"));
    const QByteArray originalXml = QByteArrayLiteral("<Catalog><CUnit id=\"BinaryUnit\"/></Catalog>");
    QVERIFY(writeTextFile(xmlPath, originalXml));
    QByteArray modelBytes;
    modelBytes.append('\0');
    modelBytes.append("BinaryUnit");
    modelBytes.append('\0');
    QVERIFY(writeTextFile(binaryPath, modelBytes));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    int unitIndex = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        if (analysis.nodes[i].elementName == QStringLiteral("CUnit") && analysis.nodes[i].id == QStringLiteral("BinaryUnit"))
            unitIndex = i;
    }
    QVERIFY(unitIndex >= 0);

    RenamePlan plan;
    plan.valid = true;
    RenamePlanItem item;
    item.nodeIndex = unitIndex;
    item.oldId = QStringLiteral("BinaryUnit");
    item.newId = QStringLiteral("RenamedUnit");
    item.role = UnitFamilyRole::Unit;
    item.selected = true;
    plan.items << item;

    const RenamePreviewReport preview = ReferenceRenamer().preview(analysis, plan);
    QVERIFY(!preview.valid);
    QVERIFY(preview.noApplicableItems);
    const QString previewNotes = (preview.warnings + preview.conflicts).join(QStringLiteral(" "));
    QVERIFY(previewNotes.contains(QStringLiteral("non-rewritable strong references")));
    QVERIFY(previewNotes.contains(QStringLiteral("binary-unconfirmed")));
    QVERIFY(previewNotes.contains(QStringLiteral("Model.m3")));

    const RenameApplyResult applied = ReferenceRenamer().apply(analysis, plan, dir.path(), {});
    QVERIFY(!applied.success);
    QVERIFY(applied.noApplicableItems);
    QVERIFY(applied.warnings.join(QStringLiteral(" ")).contains(QStringLiteral("Model.m3")));

    QFile unchanged(xmlPath);
    QVERIFY(unchanged.open(QIODevice::ReadOnly));
    QCOMPARE(unchanged.readAll(), originalXml);
}

void CoreTests::referenceRenameDistinguishesSkippedStepFromFailure()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Units.xml"));
    const QString binaryPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Protected.m3"));
    const QByteArray original = QByteArrayLiteral("<Catalog><CUnit id=\"ProtectedUnit\"/><CUnit id=\"FreeUnit\"/></Catalog>");
    QVERIFY(writeTextFile(path, original));
    QByteArray binary;
    binary.append('\0');
    binary.append("ProtectedUnit");
    binary.append('\0');
    QVERIFY(writeTextFile(binaryPath, binary));
    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    const auto itemFor = [&](const QString &id) {
        RenamePlanItem item;
        for (int i = 0; i < analysis.nodes.size(); ++i)
            if (analysis.nodes[i].elementName == QStringLiteral("CUnit") && analysis.nodes[i].id == id)
                item.nodeIndex = i;
        item.oldId = id;
        item.newId = id + QStringLiteral("Renamed");
        item.selected = true;
        return item;
    };
    RenamePlan safe;
    safe.valid = true;
    safe.items << itemFor(QStringLiteral("FreeUnit"));
    QVERIFY(safe.items[0].nodeIndex >= 0);
    ReferenceRenamer renamer;
    RenamePlan invalid = safe;
    invalid.valid = false;
    invalid.conflicts << QStringLiteral("Conflicting target ID.");
    QVERIFY(!renamer.preview(analysis, invalid).noApplicableItems);
    const auto invalidApply = renamer.apply(analysis, invalid, dir.path(), {});
    QVERIFY(!invalidApply.success);
    QVERIFY(!invalidApply.noApplicableItems);

    // A missing source is a hard failure, even if the wizard is allowed to
    // continue after a step whose entire selection was filtered out.
    QVERIFY(QFile::remove(path));
    const auto missing = renamer.preview(analysis, safe);
    QVERIFY(!missing.valid);
    QVERIFY(!missing.noApplicableItems);
    const auto missingApply = renamer.apply(analysis, safe, dir.path(), {});
    QVERIFY(!missingApply.success);
    QVERIFY(!missingApply.noApplicableItems);
    QVERIFY(writeTextFile(path, original));
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    RenamePlan mixed;
    mixed.valid = true;
    mixed.items << itemFor(QStringLiteral("ProtectedUnit")) << itemFor(QStringLiteral("FreeUnit"));
    const auto preview = renamer.preview(analysis, mixed);
    QVERIFY2(preview.valid, qPrintable(preview.conflicts.join(QStringLiteral("\n"))));
    QVERIFY(!preview.noApplicableItems);
    QCOMPARE(preview.identitiesRenamed, 1);
    const auto applied = renamer.apply(analysis, mixed, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));
    QVERIFY(!applied.noApplicableItems);
    QCOMPARE(applied.identitiesRenamed, 1);
    QFile output(path);
    QVERIFY(output.open(QIODevice::ReadOnly));
    const QByteArray bytes = output.readAll();
    QVERIFY(bytes.contains("id=\"ProtectedUnit\""));
    QVERIFY(!bytes.contains("ProtectedUnitRenamed"));
    QVERIFY(bytes.contains("id=\"FreeUnitRenamed\""));
}

void CoreTests::referenceRenameDoesNotRewriteFilterFields()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Family.xml"));
    const QByteArray original = QByteArrayLiteral(
        "<Catalog><CUnit id=\"Vassel\"/>"
        "<CActorUnit id=\"ActorVassel\" unitName=\"Vassel\">"
        "<On Send=\"AnimPlay Beam1 Death 0 -1.000000 -1.000000 1.500000 AsDuration\"/>"
        "</CActorUnit>"
        "<CWeapon id=\"Gun\"><TargetFilters value=\"Visible;ActorVassel,Hidden,Invulnerable\"/></CWeapon>"
        "<CEffectDamage id=\"Blast\"><SearchFilters value=\"Visible;ActorVassel,Dead,Hidden\"/></CEffectDamage>"
        "<CBehaviorBuff id=\"Buff\"><Modification><VitalMaxArray index=\"Shields\" value=\"15\"/></Modification></CBehaviorBuff>"
        "<CActorUnit id=\"StatusActor\"><StatusColors index=\"ActorVassel\" value=\"255,255,255\"/>"
        "<VitalColors index=\"ActorVassel\" value=\"255,255,255\"/><VitalNames index=\"ActorVassel\" value=\"Name\"/></CActorUnit>"
        "<CUnit id=\"Indexed\"><Collide index=\"ActorVassel\" value=\"1\"/></CUnit>"
        "<CModel id=\"Model\"><Events><Anim value=\"Death,00\"/></Events></CModel>"
        "</Catalog>");
    QVERIFY(writeTextFile(path, original));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    const UnitFamily family = UnitFamilyDetector().detect(analysis).front();
    const RenamePlan plan = StandardNamePlanner().plan(analysis, family, QStringLiteral("Vessel"));
    QVERIFY(plan.valid);

    const RenameApplyResult applied = ReferenceRenamer().apply(analysis, plan, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));

    QFile rewritten(path);
    QVERIFY(rewritten.open(QIODevice::ReadOnly));
    const QString output = QString::fromUtf8(rewritten.readAll());
    QVERIFY(output.contains(QStringLiteral("id=\"Vessel\"")));
    QCOMPARE(output.count(QStringLiteral("id=\"Vessel\"")), 2);
    QVERIFY(output.contains(QStringLiteral("unitName=\"Vessel\"")));
    QVERIFY(output.contains(QStringLiteral("TargetFilters value=\"Visible;ActorVassel,Hidden,Invulnerable\"")));
    QVERIFY(output.contains(QStringLiteral("SearchFilters value=\"Visible;ActorVassel,Dead,Hidden\"")));
    QVERIFY(output.contains(QStringLiteral("VitalMaxArray index=\"Shields\"")));
    QVERIFY(output.contains(QStringLiteral("StatusColors index=\"ActorVassel\"")));
    QVERIFY(output.contains(QStringLiteral("VitalColors index=\"ActorVassel\"")));
    QVERIFY(output.contains(QStringLiteral("VitalNames index=\"ActorVassel\"")));
    QVERIFY(output.contains(QStringLiteral("Collide index=\"ActorVassel\"")));
    QVERIFY(output.contains(QStringLiteral("Send=\"AnimPlay Beam1 Death 0 -1.000000 -1.000000 1.500000 AsDuration\"")));
    QVERIFY(output.contains(QStringLiteral("Anim value=\"Death,00\"")));
}

void CoreTests::referenceRenameDoesNotRewriteUntypedEnumValues()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Enums.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CValidatorUnitCompareRange id=\"CustomMotionValidator\"/>"
        "<CWeaponLegacy id=\"Weapon\"><AllowedMovement value=\"CustomMotionValidator\"/></CWeaponLegacy>"
        "<CAbilBehavior id=\"Ability\"><ValidatorArray value=\"CustomMotionValidator\"/></CAbilBehavior>"
        "</Catalog>")));

    AnalysisResult analysis;
    QString analysisError;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(), {}, &analysis, &analysisError), qPrintable(analysisError));
    const auto validator = std::find_if(analysis.nodes.cbegin(), analysis.nodes.cend(), [](const DataNode &node) {
        return node.elementName == QStringLiteral("CValidatorUnitCompareRange")
            && node.id == QStringLiteral("CustomMotionValidator");
    });
    QVERIFY(validator != analysis.nodes.cend());
    const int validatorIndex = int(std::distance(analysis.nodes.cbegin(), validator));

    RenamePlan plan;
    plan.valid = true;
    RenamePlanItem item;
    item.nodeIndex = validatorIndex;
    item.oldId = QStringLiteral("CustomMotionValidator");
    item.newId = QStringLiteral("Ability@Validator");
    item.role = UnitFamilyRole::Validator;
    plan.items.append(item);

    const RenameApplyResult applied = ReferenceRenamer().apply(analysis, plan, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));
    QFile rewritten(path);
    QVERIFY(rewritten.open(QIODevice::ReadOnly));
    const QString output = QString::fromUtf8(rewritten.readAll());
    QVERIFY(output.contains(QStringLiteral("id=\"Ability@Validator\"")));
    QVERIFY(output.contains(QStringLiteral("AllowedMovement value=\"CustomMotionValidator\"")));
    QVERIFY(output.contains(QStringLiteral("ValidatorArray value=\"Ability@Validator\"")));
}

void CoreTests::referenceRenameDoesNotRewriteParentFields()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Family.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CButton id=\"Zealot\"/>"
        "<CUnit id=\"Zealot\" default=\"1\"/>"
        "<CButton id=\"Train\" HotkeyAlias=\"Zealot\"/>"
        "<CUnit id=\"CustomZealot\" parent=\"Zealot\"/>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    int zealotButton = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        if (analysis.nodes[i].elementName == QStringLiteral("CButton") && analysis.nodes[i].id == QStringLiteral("Zealot"))
            zealotButton = i;
    }
    QVERIFY(zealotButton >= 0);

    RenamePlan plan;
    plan.valid = true;
    RenamePlanItem item;
    item.nodeIndex = zealotButton;
    item.oldId = QStringLiteral("Zealot");
    item.newId = QStringLiteral("Zealot@Ability6");
    item.selected = true;
    plan.items << item;

    const RenameApplyResult applied = ReferenceRenamer().apply(analysis, plan, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));

    QFile rewritten(path);
    QVERIFY(rewritten.open(QIODevice::ReadOnly));
    const QString output = QString::fromUtf8(rewritten.readAll());
    QVERIFY(output.contains(QStringLiteral("<CButton id=\"Zealot@Ability6\"")));
    QVERIFY(output.contains(QStringLiteral("HotkeyAlias=\"Zealot@Ability6\"")));
    QVERIFY(output.contains(QStringLiteral("parent=\"Zealot\"")));
    QVERIFY(output.contains(QStringLiteral("parent=\"Zealot\"")));
    QVERIFY(!output.contains(QStringLiteral("parent=\"Zealot@Ability6\"")));
}

void CoreTests::referenceRenameUsesTypedCatalogFields()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Typed.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CUnit id=\"Ghost2\"/>"
        "<CActorUnit id=\"GhostActor\" unitName=\"Ghost2\"><Model value=\"Ghost2\"/></CActorUnit>"
        "<CModel id=\"Ghost2\"/>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    const auto nodeIndex = [&analysis](const QString &type, const QString &id) {
        for (int index = 0; index < analysis.nodes.size(); ++index) {
            const DataNode &node = analysis.nodes[index];
            if (node.elementName == type && node.id == id)
                return index;
        }
        return -1;
    };

    RenamePlan plan;
    plan.valid = true;
    RenamePlanItem unitItem;
    unitItem.nodeIndex = nodeIndex(QStringLiteral("CUnit"), QStringLiteral("Ghost2"));
    unitItem.oldId = QStringLiteral("Ghost2");
    unitItem.newId = QStringLiteral("GhostCustom");
    unitItem.role = UnitFamilyRole::Unit;
    unitItem.selected = true;
    plan.items.append(unitItem);

    RenamePlanItem modelItem;
    modelItem.nodeIndex = nodeIndex(QStringLiteral("CModel"), QStringLiteral("Ghost2"));
    modelItem.oldId = QStringLiteral("Ghost2");
    modelItem.newId = QStringLiteral("GhostCustom@Model");
    modelItem.role = UnitFamilyRole::Model;
    modelItem.selected = true;
    plan.items.append(modelItem);
    QVERIFY(unitItem.nodeIndex >= 0);
    QVERIFY(modelItem.nodeIndex >= 0);

    const RenameApplyResult applied = ReferenceRenamer().apply(analysis, plan, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));

    QFile rewritten(path);
    QVERIFY(rewritten.open(QIODevice::ReadOnly));
    const QString output = QString::fromUtf8(rewritten.readAll());
    QVERIFY(output.contains(QStringLiteral("<CUnit id=\"GhostCustom\"")));
    QVERIFY(output.contains(QStringLiteral("<CModel id=\"GhostCustom@Model\"")));
    QVERIFY(output.contains(QStringLiteral("unitName=\"GhostCustom\"")));
    QVERIFY(output.contains(QStringLiteral("<Model value=\"GhostCustom@Model\"")));
    QVERIFY(!output.contains(QStringLiteral("unitName=\"GhostCustom@Model\"")));
}

void CoreTests::referenceRenameActorIdDoesNotRewriteUnitScope()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("ActorScope.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CUnit id=\"Probe\"/>"
        "<CActorUnit id=\"Probe\" unitName=\"Probe\"/>"
        "<CActorUnit id=\"Probe2\" unitName=\"Probe2\"/>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    int actorProbe = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        const DataNode &node = analysis.nodes[i];
        if (node.elementName == QStringLiteral("CActorUnit") && node.id == QStringLiteral("Probe"))
            actorProbe = i;
    }
    QVERIFY(actorProbe >= 0);

    RenamePlan plan;
    plan.valid = true;
    RenamePlanItem item;
    item.nodeIndex = actorProbe;
    item.oldId = QStringLiteral("Probe");
    item.newId = QStringLiteral("Probe@Actor");
    item.role = UnitFamilyRole::Actor;
    item.selected = true;
    plan.items.append(item);

    const RenameApplyResult applied = ReferenceRenamer().apply(analysis, plan, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));

    QFile rewritten(path);
    QVERIFY(rewritten.open(QIODevice::ReadOnly));
    const QString output = QString::fromUtf8(rewritten.readAll());
    QVERIFY(output.contains(QStringLiteral("<CActorUnit id=\"Probe@Actor\" unitName=\"Probe\"")));
    QVERIFY(output.contains(QStringLiteral("<CActorUnit id=\"Probe2\" unitName=\"Probe2\"")));
    QVERIFY(!output.contains(QStringLiteral("unitName=\"Probe@Actor\"")));
}

void CoreTests::referenceRenameSkipsOccupiedTargetWhenOwnerNotMoved()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Family.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CUnit id=\"Alpha\"/>"
        "<CUnit id=\"Beta\"/>"
        "<CUnit id=\"Watcher\" ref=\"Alpha Beta\"/>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    int alpha = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        if (analysis.nodes[i].id == QStringLiteral("Alpha"))
            alpha = i;
    }
    QVERIFY(alpha >= 0);

    RenamePlan plan;
    plan.valid = true;
    RenamePlanItem item;
    item.nodeIndex = alpha;
    item.oldId = QStringLiteral("Alpha");
    item.newId = QStringLiteral("Beta");
    item.selected = true;
    plan.items << item;

    const RenameApplyResult applied = ReferenceRenamer().apply(analysis, plan, dir.path(), {});
    QVERIFY(!applied.success);

    QFile unchanged(path);
    QVERIFY(unchanged.open(QIODevice::ReadOnly));
    const QString output = QString::fromUtf8(unchanged.readAll());
    QCOMPARE(output.count(QStringLiteral("id=\"Beta\"")), 1);
    QVERIFY(output.contains(QStringLiteral("id=\"Alpha\"")));
}

void CoreTests::referenceRenameRollback()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Family.xml"));
    const QByteArray original = QByteArrayLiteral("<Catalog><CUnit id=\"Vassel\" actor=\"ActorVassel\"/><CActorUnit id=\"ActorVassel\" unitName=\"Vassel\"/></Catalog>");
    QVERIFY(writeTextFile(path, original));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error));
    const UnitFamily family = UnitFamilyDetector().detect(analysis).front();
    const RenamePlan plan = StandardNamePlanner().plan(analysis, family, QStringLiteral("Vessel"));
    ReferenceRenamer renamer; renamer.setFailureInjectionStep(QStringLiteral("after-commit"));
    const RenameApplyResult applied = renamer.apply(analysis, plan, dir.path(), {});
    QVERIFY(!applied.success);
    QFile restored(path); QVERIFY(restored.open(QIODevice::ReadOnly)); QCOMPARE(restored.readAll(), original);
}

void CoreTests::normalizedDuplicateIgnoresOnlyRootIdentity()
{
    XmlLoader loader;
    QVector<DataNode> nodes;
    QString error;
    const QByteArray xml = R"xml(<Catalog>
      <CEffect id="A" name="First"><Value b="2" a="1"/><Link id="Nested"/></CEffect>
      <CEffect name="Second" id="B">
        <Value a="1" b="2"/><Link id="Nested"/>
      </CEffect>
      <CEffect id="C"><Value a="9" b="2"/><Link id="Nested"/></CEffect>
    </Catalog>)xml";
    QVERIFY2(loader.extractNodes(QStringLiteral("Effects.xml"), xml, &nodes, &error), qPrintable(error));
    const auto hash = [&nodes](const QString &id) {
        for (const DataNode &node : nodes) if (node.id == id) return node.contentHash;
        return QString();
    };
    QCOMPARE(hash(QStringLiteral("A")), hash(QStringLiteral("B")));
    QVERIFY(hash(QStringLiteral("A")) != hash(QStringLiteral("C")));
}

void CoreTests::tokenAwareReplacementVariants()
{
    QString value = QStringLiteral("BossDamageB Effect,BossDamageB CEffect,BossDamageB BossDamageB,Other Other BossDamageB BossDamageBigger");
    QCOMPARE(MergeService::replaceIdTokens(&value, QStringLiteral("BossDamageB"), QStringLiteral("BossDamageA")), 5);
    QCOMPARE(value, QStringLiteral("BossDamageA Effect,BossDamageA CEffect,BossDamageA BossDamageA,Other Other BossDamageA BossDamageBigger"));
    QCOMPARE(MergeService::countIdTokens(value, QStringLiteral("BossDamageB")), 0);
    QVERIFY(value.endsWith(QStringLiteral("BossDamageBigger")));
}

void CoreTests::numericOnlyIdsAreNotRewritten()
{
    QString numeric = QStringLiteral("Period=\"1\" Range=\"2\" PassChance 1.000000 InfoArray[26]");
    QCOMPARE(MergeService::replaceIdTokens(&numeric, QStringLiteral("1"), QStringLiteral("Ghost2@Requirement11")), 0);
    QCOMPARE(MergeService::replaceIdTokens(&numeric, QStringLiteral("26"), QStringLiteral("HugeSwarmQueen@Requirement")), 0);
    QCOMPARE(numeric, QStringLiteral("Period=\"1\" Range=\"2\" PassChance 1.000000 InfoArray[26]"));
    QCOMPARE(MergeService::countIdTokens(numeric, QStringLiteral("1")), 0);

    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Numeric.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CUnit id=\"Hero\" period=\"1\" effect=\"1\"/>"
        "<CEffectDamage id=\"1\"><Amount value=\"5\"/></CEffectDamage>"
        "<CEffectDamage id=\"2\"><Amount value=\"5\"/></CEffectDamage>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    int heroIndex = -1;
    int oneIndex = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        if (analysis.nodes[i].id == QStringLiteral("Hero"))
            heroIndex = i;
        if (analysis.nodes[i].id == QStringLiteral("1"))
            oneIndex = i;
    }
    QVERIFY(heroIndex >= 0);
    QVERIFY(oneIndex >= 0);
    QVERIFY(!analysis.nodes[heroIndex].referencedIds.contains(QStringLiteral("1")));
    QVERIFY(std::none_of(analysis.duplicateContentGroups.cbegin(), analysis.duplicateContentGroups.cend(),
                         [](const DuplicateContentGroup &group) { return group.mergeCandidate; }));

    RenamePlan plan;
    plan.valid = true;
    RenamePlanItem item;
    item.nodeIndex = oneIndex;
    item.oldId = QStringLiteral("1");
    item.newId = QStringLiteral("Hero@Effect");
    item.selected = true;
    plan.items << item;
    const RenameApplyResult applied = ReferenceRenamer().apply(analysis, plan, dir.path(), {});
    QVERIFY(!applied.success);

    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QByteArray unchanged = file.readAll();
    QVERIFY(unchanged.contains("period=\"1\""));
    QVERIFY(unchanged.contains("effect=\"1\""));
    QVERIFY(unchanged.contains("id=\"1\""));
}

void CoreTests::objectsIndexUsesScopedSpansAndIgnoresComments()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path=QDir(dir.path()).absoluteFilePath(QStringLiteral("Objects"));
    QVERIFY(writeTextFile(path,QByteArrayLiteral(
        "// CommentOnly\n"
        "ObjectUnit { Type=\"OldUnit\" Name=\"OldUnit\" } // OldUnit\n"
        "ObjectDoodad { Type=\"Shared\" }\n")));

    AnalysisResult analysis;
    analysis.rootFolder=dir.path();
    ScannedFileInfo file;
    file.filePath=path;
    file.size=QFileInfo(path).size();
    analysis.scannedFiles={file};
    const auto node=[](const QString &catalog,const QString &id) {
        DataNode value;
        value.sourceFile=QStringLiteral("GameData/TestData.xml");
        value.elementName=catalog;
        value.id=id;
        return value;
    };
    analysis.nodes={node(QStringLiteral("CUnit"),QStringLiteral("OldUnit")),
                    node(QStringLiteral("CEffectDamage"),QStringLiteral("OldUnit")),
                    node(QStringLiteral("CDoodad"),QStringLiteral("Shared")),
                    node(QStringLiteral("CEffectDamage"),QStringLiteral("Shared")),
                    node(QStringLiteral("CUnit"),QStringLiteral("CommentOnly"))};

    sc2dh::refs::UnifiedReferenceIndex index;
    index.build(analysis);
    const auto oldRefs=index.referencesToId(QStringLiteral("OldUnit"));
    int typedUnit=0, unknownUnit=0, unknownEffect=0, typedEffect=0;
    for(const auto &record:oldRefs) {
        if(record.kind!=sc2dh::refs::ReferenceKind::PlacementRoot) continue;
        if(record.targetCatalog==QStringLiteral("cunit")) {
            if(record.rewritable && record.strength==sc2dh::refs::ReferenceStrength::Strong) ++typedUnit;
            if(!record.rewritable && record.strength==sc2dh::refs::ReferenceStrength::Blocking) ++unknownUnit;
        }
        if(record.targetCatalog==QStringLiteral("ceffect")) {
            if(record.rewritable) ++typedEffect;
            else ++unknownEffect;
        }
    }
    QCOMPARE(typedUnit,1);
    QCOMPARE(unknownUnit,1);
    QCOMPARE(typedEffect,0);
    QCOMPARE(unknownEffect,1);
    const auto sharedRefs=index.referencesToId(QStringLiteral("Shared"));
    QCOMPARE(sharedRefs.size(),1);
    QCOMPARE(sharedRefs.constFirst().targetCatalog,QStringLiteral("cdoodad"));
    QVERIFY(sharedRefs.constFirst().rewritable);
    QVERIFY(index.referencesToId(QStringLiteral("CommentOnly")).isEmpty());

    const QString utf16=QStringLiteral("ObjectUnit { Type=\"OldUnit\" }\n");
    const QByteArray utf16Bytes(reinterpret_cast<const char *>(utf16.utf16()),utf16.size()*2);
    QVERIFY(writeTextFile(path,utf16Bytes));
    analysis.scannedFiles[0].size=utf16Bytes.size();
    index.build(analysis);
    const auto utf16Refs=index.referencesToId(QStringLiteral("OldUnit"));
    QCOMPARE(utf16Refs.size(),1);
    QCOMPARE(utf16Refs.constFirst().targetCatalog,QStringLiteral("cunit"));
    QVERIFY(utf16Refs.constFirst().rewritable);
}

void CoreTests::unifiedReferenceIndexClassifiesStrongWeakAssetAndBinaryReferences()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QDir root(dir.path());
    QVERIFY(root.mkpath(QStringLiteral("GameData")));
    QVERIFY(root.mkpath(QStringLiteral("scripts")));
    QVERIFY(root.mkpath(QStringLiteral("Assets")));

    const QString objectsPath = root.absoluteFilePath(QStringLiteral("Objects"));
    const QString scriptPath = root.absoluteFilePath(QStringLiteral("scripts/MapScript.galaxy"));
    const QString mapInfoPath = root.absoluteFilePath(QStringLiteral("MapInfo.txt"));
    const QString treeAssetPath = root.absoluteFilePath(QStringLiteral("Assets/Tree.m3"));
    const QString binaryAssetPath = root.absoluteFilePath(QStringLiteral("Assets/BinaryBlob.m3"));

    QVERIFY(writeTextFile(objectsPath, QByteArrayLiteral(
        "ObjectUnit { Id = 1 Unit = \"Marine\" Position = (10, 10, 0) }\n"
        "ObjectDoodad { Id = 2 Type = \"TreeDoodad\" Position = (20, 20, 0) }\n")));
    QVERIFY(writeTextFile(scriptPath, QByteArrayLiteral(
        "void InitMap() { CatalogFieldValueGet(c_gameCatalogEffect, \"DamageEffect\", \"Amount\", 0); }\n")));
    QVERIFY(writeTextFile(mapInfoPath, QByteArrayLiteral("Preview=Assets/Tree.m3\n")));
    QVERIFY(writeTextFile(treeAssetPath, QByteArrayLiteral("binary model payload")));
    QVERIFY(writeTextFile(binaryAssetPath, QByteArrayLiteral("opaque Marine token in binary payload")));

    AnalysisResult analysis;
    analysis.rootFolder = dir.path();
    const auto scanned = [](const QString &path, bool xml = false, bool data = false) {
        ScannedFileInfo file;
        file.filePath = path;
        file.isXml = xml;
        file.isSc2DataLike = data;
        file.size = QFileInfo(path).size();
        return file;
    };
    analysis.scannedFiles = {
        scanned(objectsPath),
        scanned(scriptPath),
        scanned(mapInfoPath),
        scanned(treeAssetPath),
        scanned(binaryAssetPath)
    };

    DataNode marine;
    marine.sourceFile = QStringLiteral("GameData/UnitData.xml");
    marine.elementName = QStringLiteral("CUnit");
    marine.id = QStringLiteral("Marine");
    marine.referencedIds = {QStringLiteral("MarineActor")};
    marine.lineNumber = 3;

    DataNode actor;
    actor.sourceFile = QStringLiteral("GameData/ActorData.xml");
    actor.elementName = QStringLiteral("CActorUnit");
    actor.id = QStringLiteral("MarineActor");

    DataNode doodad;
    doodad.sourceFile = QStringLiteral("GameData/DoodadData.xml");
    doodad.elementName = QStringLiteral("CDoodad");
    doodad.id = QStringLiteral("TreeDoodad");

    DataNode effect;
    effect.sourceFile = QStringLiteral("GameData/EffectData.xml");
    effect.elementName = QStringLiteral("CEffectDamage");
    effect.id = QStringLiteral("DamageEffect");

    analysis.nodes = {marine, actor, doodad, effect};

    sc2dh::refs::UnifiedReferenceIndex index;
    index.build(analysis);

    const QVector<sc2dh::refs::ReferenceRecord> actorRefs =
        index.referencesToId(QStringLiteral("MarineActor"));
    QVERIFY(std::any_of(actorRefs.cbegin(), actorRefs.cend(), [](const sc2dh::refs::ReferenceRecord &record) {
        return record.kind == sc2dh::refs::ReferenceKind::TypedXml
            && record.strength == sc2dh::refs::ReferenceStrength::Strong
            && record.sourceId == QStringLiteral("Marine")
            && record.rewritable;
    }));

    const QVector<sc2dh::refs::ReferenceRecord> marineRefs =
        index.referencesToId(QStringLiteral("Marine"));
    QVERIFY(std::any_of(marineRefs.cbegin(), marineRefs.cend(), [](const sc2dh::refs::ReferenceRecord &record) {
        return record.kind == sc2dh::refs::ReferenceKind::PlacementRoot
            && record.strength == sc2dh::refs::ReferenceStrength::Strong
            && record.sourceFile == QStringLiteral("Objects");
    }));
    QVERIFY(std::any_of(marineRefs.cbegin(), marineRefs.cend(), [](const sc2dh::refs::ReferenceRecord &record) {
        return record.kind == sc2dh::refs::ReferenceKind::BinaryUnconfirmed
            && record.strength == sc2dh::refs::ReferenceStrength::Blocking
            && !record.rewritable;
    }));
    QVERIFY(index.hasNonRewritableStrongReferenceToId(QStringLiteral("Marine")));

    const QVector<sc2dh::refs::ReferenceRecord> effectRefs =
        index.referencesToId(QStringLiteral("DamageEffect"));
    QVERIFY(std::any_of(effectRefs.cbegin(), effectRefs.cend(), [](const sc2dh::refs::ReferenceRecord &record) {
        return record.kind == sc2dh::refs::ReferenceKind::ScriptText
            && record.strength == sc2dh::refs::ReferenceStrength::Strong
            && record.sourceFile == QStringLiteral("scripts/MapScript.galaxy")
            && record.lineNumber == 1;
    }));
    QVERIFY(!index.hasNonRewritableStrongReferenceToId(QStringLiteral("DamageEffect")));

    const QVector<sc2dh::refs::ReferenceRecord> assetRefs =
        index.referencesToAsset(QStringLiteral("Assets/Tree.m3"));
    QVERIFY(std::any_of(assetRefs.cbegin(), assetRefs.cend(), [](const sc2dh::refs::ReferenceRecord &record) {
        return record.kind == sc2dh::refs::ReferenceKind::AssetText
            && record.strength == sc2dh::refs::ReferenceStrength::Strong
            && record.sourceFile == QStringLiteral("MapInfo.txt");
    }));
}

void CoreTests::mergePreviewAndApplyRedirectBeforeDelete()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString file = QDir(dir.path()).absoluteFilePath(QStringLiteral("Effects.xml"));
    QVERIFY(writeTextFile(file, QByteArrayLiteral(
        "<Catalog><CEffect id=\"BossDamage01\"><Amount value=\"5\"/></CEffect>"
        "<CEffect id=\"BossDamage02\"><Amount value=\"5\"/></CEffect>"
        "<CUnit id=\"Actor\" PowerupEffect=\"BossDamage02\"><AINotifyEffect value=\"BossDamage02\"/></CUnit><CAbilEffectTarget id=\"Ability\"><Effect value=\"BossDamage02\"/></CAbilEffectTarget></Catalog>")));
    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    int keep = -1, remove = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        if (analysis.nodes[i].id == QStringLiteral("BossDamage01")) keep = i;
        if (analysis.nodes[i].id == QStringLiteral("BossDamage02") && analysis.nodes[i].elementName == QStringLiteral("CEffect")) remove = i;
    }
    QVERIFY(keep >= 0 && remove >= 0);
    MergeRequest request{keep, {remove}};
    MergeService service;
    const MergePreview preview = service.preview(analysis, request);
    QVERIFY(preview.valid);
    QCOMPARE(preview.keptId, QStringLiteral("BossDamage01"));
    QCOMPARE(preview.nodesDeleted, 1);
    QCOMPARE(preview.referencesRedirected, 3);
    const MergeApplyResult applied = service.apply(analysis, request, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));
    QFile rewritten(file);
    QVERIFY(rewritten.open(QIODevice::ReadOnly));
    const QString output = QString::fromUtf8(rewritten.readAll());
    QCOMPARE(MergeService::countIdTokens(output, QStringLiteral("BossDamage02")), 0);
    QVERIFY(output.contains(QStringLiteral("PowerupEffect=\"BossDamage01\"")));
    QVERIFY(output.contains(QStringLiteral("AINotifyEffect value=\"BossDamage01\"")));
    QVERIFY(output.contains(QStringLiteral("<Effect value=\"BossDamage01\"")));
}

void CoreTests::mergeAllowsManualUnrelatedExactDuplicateAndActorEvents()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString file = QDir(dir.path()).absoluteFilePath(QStringLiteral("Effects.xml"));
    QVERIFY(writeTextFile(file, QByteArrayLiteral(
        "<Catalog>"
        "<CEffectDamage id=\"AlphaEffect\"><Amount value=\"5\"/></CEffectDamage>"
        "<CEffectDamage id=\"BetaEffect\"><Amount value=\"5\"/></CEffectDamage>"
        "<CActorUnit id=\"Actor\"><On Terms=\"Effect,BetaEffect,Start\" Send=\"Create BetaEffect\"/>"
        "<On index=\"9\" Terms=\"Effect,BetaEffect,Start\" Send=\"Create BetaEffect\"/>"
        "<On><Terms value=\"Effect,BetaEffect,Start BetaEffectExtra\"/><Send value=\"Create BetaEffect\"/></On></CActorUnit>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    int keep = -1;
    int remove = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        if (analysis.nodes[i].elementName == QStringLiteral("CEffectDamage")
            && analysis.nodes[i].id == QStringLiteral("AlphaEffect"))
            keep = i;
        if (analysis.nodes[i].elementName == QStringLiteral("CEffectDamage")
            && analysis.nodes[i].id == QStringLiteral("BetaEffect"))
            remove = i;
    }
    QVERIFY(keep >= 0);
    QVERIFY(remove >= 0);

    const auto duplicateGroup = std::find_if(analysis.duplicateContentGroups.cbegin(),
                                             analysis.duplicateContentGroups.cend(),
                                             [&](const DuplicateContentGroup &group) {
                                                 return group.nodeIndices.contains(keep)
                                                     && group.nodeIndices.contains(remove);
                                             });
    QVERIFY(duplicateGroup != analysis.duplicateContentGroups.cend());
    QVERIFY(duplicateGroup->mergeCandidate);
    QVERIFY(!duplicateGroup->autoRecommended);
    QCOMPARE(duplicateGroup->commonIdMask, QStringLiteral("unrelated IDs"));

    const MergePreview preview = MergeService().preview(analysis, MergeRequest{keep, {remove}});
    QVERIFY2(preview.valid, qPrintable(preview.warnings.join(QStringLiteral("; "))));
    QCOMPARE(preview.keptId, QStringLiteral("AlphaEffect"));

    const MergeApplyResult applied = MergeService().apply(analysis, MergeRequest{keep, {remove}}, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));
    QFile rewritten(file);
    QVERIFY(rewritten.open(QIODevice::ReadOnly));
    const QString output = QString::fromUtf8(rewritten.readAll());
    QVERIFY(!output.contains(QStringLiteral("<CEffectDamage id=\"BetaEffect\"")));
    QVERIFY(output.contains(QStringLiteral("Terms=\"Effect,AlphaEffect,Start\"")));
    QVERIFY(output.contains(QStringLiteral("Send=\"Create AlphaEffect\"")));
    QVERIFY(output.contains(QStringLiteral("index=\"9\" Terms=\"Effect,AlphaEffect,Start\"")));
    QVERIFY(output.contains(QStringLiteral("value=\"Effect,AlphaEffect,Start BetaEffectExtra\"")));
    QVERIFY(output.contains(QStringLiteral("<CEffectDamage id=\"AlphaEffect\"")));
    QCOMPARE(MergeService::countIdTokens(output, QStringLiteral("BetaEffect")), 0);
}

void CoreTests::mergeRewritesNonXmlReferenceFiles()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("scripts")));
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("TriggerLibs")));
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("Triggers")));

    const QString dataFile = QDir(dir.path()).absoluteFilePath(QStringLiteral("Effects.xml"));
    const QString scriptFile = QDir(dir.path()).absoluteFilePath(QStringLiteral("scripts/MapScript.galaxy"));
    const QString triggerLibFile = QDir(dir.path()).absoluteFilePath(QStringLiteral("TriggerLibs/DecorLib.galaxy"));
    const QString triggersFile = QDir(dir.path()).absoluteFilePath(QStringLiteral("Triggers/MapTriggers.SC2Triggers"));
    const QString objectsFile = QDir(dir.path()).absoluteFilePath(QStringLiteral("Objects"));
    QVERIFY(writeTextFile(dataFile, QByteArrayLiteral(
        "<Catalog><CEffect id=\"BossDamage01\"><Amount value=\"5\"/></CEffect>"
        "<CEffect id=\"BossDamage02\"><Amount value=\"5\"/></CEffect>"
        "<CUnit id=\"Actor\" PowerupEffect=\"BossDamage02\"/></Catalog>")));
    QVERIFY(writeTextFile(scriptFile, QByteArrayLiteral(
        "void Test(){ CatalogFieldValueGet(c_gameCatalogEffect, \"BossDamage02\", \"Amount\", 0); string keep = \"BossDamage02Extra\"; }\n")));
    QVERIFY(writeTextFile(triggerLibFile, QByteArrayLiteral(
        "void LibTest(){ CatalogFieldValueGet(c_gameCatalogEffect, \"BossDamage02\", \"Amount\", 0); }\n")));
    QVERIFY(writeTextFile(triggersFile, QByteArrayLiteral(
        "<TriggerData><Element Type=\"ParamDef\" Id=\"EffectType\"><ParameterType><Type Value=\"gamelink\"/><GameType Value=\"Effect\"/></ParameterType></Element>"
        "<Element Type=\"Param\" Id=\"EffectValue\"><ParameterDef Type=\"ParamDef\" Id=\"EffectType\"/><Value>BossDamage02</Value><ValueType Type=\"gamelink\"/><ValueGameType Type=\"Effect\"/></Element>"
        "<Element Type=\"Param\" Id=\"DisplayValue\"><Value>BossDamage02Extra</Value><ValueType Type=\"string\"/></Element></TriggerData>\n")));
    QVERIFY(writeTextFile(objectsFile, QByteArrayLiteral(
        "ObjectDoodad { Type = BossDamage02 Name = BossDamage02Extra }\n")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    int keep = -1;
    int remove = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        if (analysis.nodes[i].elementName == QStringLiteral("CEffect")
            && analysis.nodes[i].id == QStringLiteral("BossDamage01"))
            keep = i;
        if (analysis.nodes[i].elementName == QStringLiteral("CEffect")
            && analysis.nodes[i].id == QStringLiteral("BossDamage02"))
            remove = i;
    }
    QVERIFY(keep >= 0);
    QVERIFY(remove >= 0);

    const MergePreview preview = MergeService().preview(analysis, MergeRequest{keep, {remove}});
    QVERIFY2(preview.valid, qPrintable(preview.warnings.join(QStringLiteral("; "))));
    QVERIFY(preview.filesChanged.contains(scriptFile));
    QVERIFY(!preview.filesChanged.contains(objectsFile));
    QVERIFY(preview.referencesRedirected >= 3);

    const MergeApplyResult applied = MergeService().apply(analysis, MergeRequest{keep, {remove}}, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));
    QVERIFY(applied.changedFiles.contains(QStringLiteral("scripts/MapScript.galaxy")));
    QVERIFY(applied.changedFiles.contains(QStringLiteral("TriggerLibs/DecorLib.galaxy")));
    QVERIFY(applied.changedFiles.contains(QStringLiteral("Triggers/MapTriggers.SC2Triggers")));
    QVERIFY(!applied.changedFiles.contains(QStringLiteral("Objects")));

    QFile script(scriptFile);
    QVERIFY(script.open(QIODevice::ReadOnly));
    const QString scriptOutput = QString::fromUtf8(script.readAll());
    QVERIFY(scriptOutput.contains(QStringLiteral("\"BossDamage01\"")));
    QVERIFY(scriptOutput.contains(QStringLiteral("\"BossDamage02Extra\"")));
    QCOMPARE(MergeService::countIdTokens(scriptOutput, QStringLiteral("BossDamage02")), 0);

    QFile triggerLib(triggerLibFile);
    QVERIFY(triggerLib.open(QIODevice::ReadOnly));
    const QString triggerLibOutput = QString::fromUtf8(triggerLib.readAll());
    QVERIFY(triggerLibOutput.contains(QStringLiteral("\"BossDamage01\"")));
    QCOMPARE(MergeService::countIdTokens(triggerLibOutput, QStringLiteral("BossDamage02")), 0);

    QFile triggers(triggersFile);
    QVERIFY(triggers.open(QIODevice::ReadOnly));
    const QString triggersOutput = QString::fromUtf8(triggers.readAll());
    QVERIFY(triggersOutput.contains(QStringLiteral(">BossDamage01<")));
    QVERIFY(triggersOutput.contains(QStringLiteral(">BossDamage02Extra<")));
    QCOMPARE(MergeService::countIdTokens(triggersOutput, QStringLiteral("BossDamage02")), 0);

    QFile objects(objectsFile);
    QVERIFY(objects.open(QIODevice::ReadOnly));
    const QString objectsOutput = QString::fromUtf8(objects.readAll());
    QVERIFY(objectsOutput.contains(QStringLiteral("Type = BossDamage02")));
    QVERIFY(objectsOutput.contains(QStringLiteral("Name = BossDamage02Extra")));
}

void CoreTests::mergeRewritesScopedObjectsCarrier()
{
    QTemporaryDir dir;QVERIFY(dir.isValid());
    const QString dataPath=QDir(dir.path()).filePath(QStringLiteral("UnitData.xml"));
    const QString objectsPath=QDir(dir.path()).filePath(QStringLiteral("Objects"));
    QVERIFY(writeTextFile(dataPath,QByteArrayLiteral(
        "<Catalog><CUnit id=\"KeepUnit\"/><CUnit id=\"OldUnit\"/></Catalog>")));
    QVERIFY(writeTextFile(objectsPath,QByteArrayLiteral(
        "ObjectUnit { Type=\"OldUnit\" Name=\"OldUnitExtra\" }\n")));
    AnalysisResult analysis;QString error;
    QVERIFY2(FolderAnalyzer().analyzeFolder(dir.path(),{},&analysis,&error),qPrintable(error));
    int keep=-1,remove=-1;
    for(int i=0;i<analysis.nodes.size();++i) {
        if(analysis.nodes[i].id==QStringLiteral("KeepUnit"))keep=i;
        if(analysis.nodes[i].id==QStringLiteral("OldUnit"))remove=i;
    }
    QVERIFY(keep>=0 && remove>=0);
    const MergeRequest request{keep,{remove}};
    const auto preview=MergeService().preview(analysis,request);
    QVERIFY2(preview.valid,qPrintable(preview.warnings.join(QStringLiteral("; "))));
    QVERIFY(preview.filesChanged.contains(objectsPath));
    const auto applied=MergeService().apply(analysis,request,dir.path(),{});
    QVERIFY2(applied.success,qPrintable(applied.error));
    QFile objects(objectsPath);QVERIFY(objects.open(QIODevice::ReadOnly));
    const QString output=QString::fromUtf8(objects.readAll());
    QVERIFY(output.contains(QStringLiteral("Type=\"KeepUnit\"")));
    QVERIFY(output.contains(QStringLiteral("Name=\"OldUnitExtra\"")));
}

void CoreTests::mergeBlocksBinaryNonRewritableReferences()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("GameData")));
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("Assets")));

    const QString file = QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/Effects.xml"));
    const QString binaryFile = QDir(dir.path()).absoluteFilePath(QStringLiteral("Assets/Model.m3"));
    const QByteArray originalXml = QByteArrayLiteral(
        "<Catalog><CEffect id=\"BossDamage01\"><Amount value=\"5\"/></CEffect>"
        "<CEffect id=\"BossDamage02\"><Amount value=\"5\"/></CEffect></Catalog>");
    QVERIFY(writeTextFile(file, originalXml));
    QByteArray binaryBytes;
    binaryBytes.append('\0');
    binaryBytes.append("BossDamage02");
    binaryBytes.append('\0');
    QVERIFY(writeTextFile(binaryFile, binaryBytes));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    int keep = -1;
    int remove = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        if (analysis.nodes[i].id == QStringLiteral("BossDamage01"))
            keep = i;
        if (analysis.nodes[i].id == QStringLiteral("BossDamage02"))
            remove = i;
    }
    QVERIFY(keep >= 0 && remove >= 0);

    const MergePreview preview = MergeService().preview(analysis, MergeRequest{keep, {remove}});
    QVERIFY(!preview.valid);
    QVERIFY(preview.warnings.join(QStringLiteral("\n")).contains(QStringLiteral("not safe text")));
    QVERIFY(preview.warnings.join(QStringLiteral("\n")).contains(QStringLiteral("Assets/Model.m3")));

    const MergeApplyResult applied = MergeService().apply(analysis, MergeRequest{keep, {remove}}, dir.path(), {});
    QVERIFY(!applied.success);

    QFile unchanged(file);
    QVERIFY(unchanged.open(QIODevice::ReadOnly));
    QCOMPARE(unchanged.readAll(), originalXml);
}

void CoreTests::mergeDoesNotRewriteSurvivingCatalogIdentityIds()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString file = QDir(dir.path()).absoluteFilePath(QStringLiteral("Effects.xml"));
    QVERIFY(writeTextFile(file, QByteArrayLiteral(
        "<Catalog><CEffect id=\"BossDamage01\"><Amount value=\"5\"/></CEffect>"
        "<CEffect id=\"BossDamage02\"><Amount value=\"5\"/></CEffect>"
        "<CUnit id=\"BossDamage02\" PowerupEffect=\"BossDamage02\"/></Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    int keep = -1;
    int remove = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        if (analysis.nodes[i].elementName == QStringLiteral("CEffect")
            && analysis.nodes[i].id == QStringLiteral("BossDamage01")) {
            keep = i;
        }
        if (analysis.nodes[i].elementName == QStringLiteral("CEffect")
            && analysis.nodes[i].id == QStringLiteral("BossDamage02")) {
            remove = i;
        }
    }
    QVERIFY(keep >= 0 && remove >= 0);

    const MergeApplyResult applied = MergeService().apply(analysis, MergeRequest{keep, {remove}}, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));

    QFile rewritten(file);
    QVERIFY(rewritten.open(QIODevice::ReadOnly));
    const QString output = QString::fromUtf8(rewritten.readAll());
    QVERIFY(output.contains(QStringLiteral("<CUnit id=\"BossDamage02\" PowerupEffect=\"BossDamage01\"")));
    QVERIFY(!output.contains(QStringLiteral("<CUnit id=\"BossDamage01\"")));
}

void CoreTests::mergeAllowsResidualOldIdWarning()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString file = QDir(dir.path()).absoluteFilePath(QStringLiteral("Effects.xml"));
    QVERIFY(writeTextFile(file, QByteArrayLiteral(
        "<Catalog><CEffect id=\"BossDamage01\"><Amount value=\"5\"/></CEffect>"
        "<CEffect id=\"BossDamage02\"><Amount value=\"5\"/></CEffect>"
        "<CUnit id=\"Actor\" PowerupEffect=\"BossDamage02\"/><CActor id=\"Status\"><StatusColors index=\"BossDamage02\" value=\"255,255,255\"/></CActor></Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    int keep = -1;
    int remove = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        if (analysis.nodes[i].id == QStringLiteral("BossDamage01"))
            keep = i;
        if (analysis.nodes[i].id == QStringLiteral("BossDamage02"))
            remove = i;
    }
    QVERIFY(keep >= 0 && remove >= 0);

    const MergeApplyResult applied = MergeService().apply(analysis, MergeRequest{keep, {remove}}, dir.path(), {});
    QVERIFY2(applied.success, qPrintable(applied.error));
    QVERIFY(!applied.warnings.isEmpty());
    QVERIFY(applied.warnings.join(QLatin1Char('\n')).contains(QStringLiteral("residual old ID token")));

    QFile rewritten(file);
    QVERIFY(rewritten.open(QIODevice::ReadOnly));
    const QString output = QString::fromUtf8(rewritten.readAll());
    QVERIFY(!output.contains(QStringLiteral("<CEffect id=\"BossDamage02\"")));
    QVERIFY(output.contains(QStringLiteral("PowerupEffect=\"BossDamage01\"")));
    QVERIFY(output.contains(QStringLiteral("StatusColors index=\"BossDamage02\"")));
}

void CoreTests::mergeRollbackOnFailure()
{
    QTemporaryDir dir;
    const QString file = QDir(dir.path()).absoluteFilePath(QStringLiteral("Data.xml"));
    const QByteArray original = QByteArrayLiteral("<Catalog><CUnit id=\"Unit01\"><V value=\"1\"/></CUnit><CUnit id=\"Unit02\"><V value=\"1\"/></CUnit><X id=\"X\" value=\"Unit02\"/></Catalog>");
    QVERIFY(writeTextFile(file, original));
    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error));
    int keep = -1, remove = -1;
    for (int i = 0; i < analysis.nodes.size(); ++i) {
        if (analysis.nodes[i].id == QStringLiteral("Unit01")) keep = i;
        if (analysis.nodes[i].id == QStringLiteral("Unit02")) remove = i;
    }
    MergeService service;
    service.setFailureInjectionStep(QStringLiteral("after-commit"));
    const MergeApplyResult result = service.apply(analysis, MergeRequest{keep, {remove}}, dir.path(), {});
    QVERIFY(!result.success);
    QFile restored(file);
    QVERIFY(restored.open(QIODevice::ReadOnly));
    QCOMPARE(restored.readAll(), original);
}

void CoreTests::unusedSafetyClassification()
{
    QTemporaryDir dir;
    const QString file = QDir(dir.path()).absoluteFilePath(QStringLiteral("Data.xml"));
    QVERIFY(writeTextFile(file, QByteArrayLiteral("<Catalog><CUnit id=\"White\"/><CUnit id=\"Scripted\"/><CUnit id=\"Safe\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("logic.galaxy")), QByteArrayLiteral("void Test(){UnitCreate(1,\"Scripted\",0,1,Point(0,0),0);}")));
    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY(analyzer.analyzeFolder(dir.path(), {QStringLiteral("White")}, &analysis, &error));
    QHash<QString, UnusedCandidateInfo> byId;
    for (const UnusedCandidateInfo &candidate : analysis.unusedCandidates)
        byId.insert(analysis.nodes[candidate.nodeIndex].id, candidate);
    QCOMPARE(byId[QStringLiteral("White")].state, CandidateState::Blocked);
    QVERIFY(byId[QStringLiteral("White")].whitelisted);
    QCOMPARE(byId[QStringLiteral("Scripted")].state, CandidateState::Blocked);
    QVERIFY(byId[QStringLiteral("Scripted")].scriptReferences > 0);
    QCOMPARE(byId[QStringLiteral("Safe")].state, CandidateState::Safe);
    QVERIFY(analysis.possibleUnusedNodeIndices.contains(byId[QStringLiteral("Safe")].nodeIndex));
}

void CoreTests::unusedReachabilityDistinguishesStatesAndPaths()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Reachability.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CPlacedUnit id=\"Placement01\" Unit=\"UsedUnit\"/>"
        "<CUnit id=\"UsedUnit\"><WeaponArray Link=\"UsedWeapon\"/></CUnit>"
        "<CWeaponLegacy id=\"UsedWeapon\"><Effect value=\"UsedDamage\"/></CWeaponLegacy>"
        "<CEffectDamage id=\"UsedDamage\"/>"
        "<CAbilEffectTarget id=\"OrphanAbil\"><Effect value=\"OrphanEffect\"/></CAbilEffectTarget>"
        "<CEffectDamage id=\"OrphanEffect\"/>"
        "<CUnit id=\"DisconnectedUnit\"/>"
        "<CUnit id=\"CollectionOnly\"/>"
        "<CDataCollectionUnit id=\"Group\"><DataRecord Entry=\"Unit,CollectionOnly\"/></CDataCollectionUnit>"
        "</Catalog>")));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    QHash<QString, UnusedCandidateInfo> byId;
    for (const UnusedCandidateInfo &candidate : analysis.unusedCandidates)
        byId.insert(analysis.nodes[candidate.nodeIndex].id, candidate);
    QCOMPARE(byId[QStringLiteral("UsedUnit")].usageState, UsageState::Used);
    QCOMPARE(byId[QStringLiteral("UsedDamage")].usageState, UsageState::Used);
    QVERIFY(byId[QStringLiteral("UsedDamage")].usagePath.join(QStringLiteral(" -> ")).contains(QStringLiteral("Placed Unit(Placement01)")));
    QVERIFY(byId[QStringLiteral("UsedDamage")].usagePath.join(QStringLiteral(" -> ")).contains(QStringLiteral("WeaponLegacy(UsedWeapon)")));
    QCOMPARE(byId[QStringLiteral("OrphanAbil")].usageState, UsageState::UnusedSubgraph);
    QCOMPARE(byId[QStringLiteral("OrphanAbil")].state, CandidateState::Safe);
    QVERIFY(analysis.possibleUnusedNodeIndices.contains(byId[QStringLiteral("OrphanAbil")].nodeIndex));
    QCOMPARE(byId[QStringLiteral("OrphanEffect")].usageState, UsageState::UnusedSubgraph);
    QCOMPARE(byId[QStringLiteral("OrphanEffect")].state, CandidateState::Safe);
    QVERIFY(analysis.possibleUnusedNodeIndices.contains(byId[QStringLiteral("OrphanEffect")].nodeIndex));
    QCOMPARE(byId[QStringLiteral("DisconnectedUnit")].usageState, UsageState::Disconnected);
    QVERIFY(analysis.possibleUnusedNodeIndices.contains(byId[QStringLiteral("DisconnectedUnit")].nodeIndex));
    QCOMPARE(byId[QStringLiteral("CollectionOnly")].usageState, UsageState::Disconnected);
    QCOMPARE(byId[QStringLiteral("CollectionOnly")].dataCollectionReferences, 1);
}

void CoreTests::unusedReachabilityUsesActorUnitNameWithoutTestRefs()
{
    struct EnvGuard
    {
        bool had = qEnvironmentVariableIsSet("SC2DH_ENABLE_TEST_REFS");
        QByteArray previous = qgetenv("SC2DH_ENABLE_TEST_REFS");
        ~EnvGuard()
        {
            if (had)
                qputenv("SC2DH_ENABLE_TEST_REFS", previous);
            else
                qunsetenv("SC2DH_ENABLE_TEST_REFS");
        }
    } guard;
    qunsetenv("SC2DH_ENABLE_TEST_REFS");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dataPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("ActorUnitName.xml"));
    const QString objectsPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Objects"));
    QVERIFY(writeTextFile(objectsPath, QByteArrayLiteral(
        "ObjectUnit { Id = 1 Unit = \"HeroUnit\" Position = (10, 10, 0) }\n")));
    QVERIFY(writeTextFile(dataPath, QByteArrayLiteral(
        "<Catalog>"
        "<CUnit id=\"HeroUnit\"/>"
        "<CActorUnit id=\"HeroActor\" unitName=\"HeroUnit\" Model=\"HeroModel\"><SoundArray value=\"HeroSound\"/>"
        "<Events><On Terms=\"Effect,NestedEffect,Start\" Send=\"Create\"/>"
        "<On Terms=\"Effect.DotEffect.Start\" Send=\"Create\"/></Events></CActorUnit>"
        "<CModel id=\"HeroModel\"/>"
        "<CSound id=\"HeroSound\"/>"
        "<CEffectDamage id=\"NestedEffect\"/>"
        "<CEffectDamage id=\"DotEffect\"/>"
        "<CUnit id=\"DeadUnit\"/>"
        "<CActorUnit id=\"DeadActor\" unitName=\"DeadUnit\" Model=\"DeadModel\"/>"
        "<CModel id=\"DeadModel\"/>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    QHash<QString, int> indexById;
    QHash<QString, UnusedCandidateInfo> byId;
    for (int i = 0; i < analysis.nodes.size(); ++i)
        indexById.insert(analysis.nodes.at(i).id, i);
    for (const UnusedCandidateInfo &candidate : analysis.unusedCandidates)
        byId.insert(analysis.nodes.at(candidate.nodeIndex).id, candidate);

    const QStringList usedVisualChain = {
        QStringLiteral("HeroUnit"), QStringLiteral("HeroActor"),
        QStringLiteral("HeroModel"), QStringLiteral("HeroSound"),
        QStringLiteral("NestedEffect"), QStringLiteral("DotEffect")
    };
    for (const QString &id : usedVisualChain) {
        QVERIFY2(byId.contains(id), qPrintable(id));
        QVERIFY2(byId.value(id).usageState == UsageState::Used
                     || byId.value(id).usageState == UsageState::Blocked,
                 qPrintable(id));
        QVERIFY2(!analysis.possibleUnusedNodeIndices.contains(indexById.value(id)), qPrintable(id));
    }
    QVERIFY(analysis.nodes.at(indexById.value(QStringLiteral("HeroUnit"))).referencedIds.contains(QStringLiteral("HeroActor")));
    QVERIFY(analysis.nodes.at(indexById.value(QStringLiteral("HeroActor"))).referencedIds.contains(QStringLiteral("HeroModel")));
    QVERIFY(analysis.nodes.at(indexById.value(QStringLiteral("HeroActor"))).referencedIds.contains(QStringLiteral("HeroSound")));
    QVERIFY(analysis.nodes.at(indexById.value(QStringLiteral("HeroActor"))).referencedIds.contains(QStringLiteral("NestedEffect")));
    QVERIFY(analysis.nodes.at(indexById.value(QStringLiteral("HeroActor"))).referencedIds.contains(QStringLiteral("DotEffect")));

    QCOMPARE(byId.value(QStringLiteral("DeadActor")).state, CandidateState::Safe);
    QCOMPARE(byId.value(QStringLiteral("DeadModel")).state, CandidateState::Safe);
}

void CoreTests::unusedObjectChainsCoverFullCatalogGraphAndPlacementRoots()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dataPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("FullChain.xml"));
    const QString objectsPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Objects"));
    const QString scriptPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("MapScript.galaxy"));
    QVERIFY(writeTextFile(objectsPath, QByteArrayLiteral(
        "ObjectUnit { Id = 1 Unit = \"UsedUnit\" Position = (10, 10, 0) }\n")));
    QVERIFY(writeTextFile(scriptPath, QByteArrayLiteral(
        "void InitMap() { CatalogFieldValueGet(c_gameCatalogEffect, \"GalaxyRootEffect\", \"Amount\", 0); }\n")));
    QVERIFY(writeTextFile(dataPath, QByteArrayLiteral(
        "<Catalog>"
        "<CUnit id=\"UsedUnit\" refs=\"UsedActor UsedWeapon\"/>"
        "<CActorUnit id=\"UsedActor\" refs=\"UsedModel UsedSound\"><On Terms=\"Effect,UsedEffect,Start\" Send=\"Create\"/></CActorUnit>"
        "<CModel id=\"UsedModel\" refs=\"UsedSound\"/>"
        "<CSound id=\"UsedSound\"/>"
        "<CWeaponLegacy id=\"UsedWeapon\" refs=\"UsedEffect\"/>"
        "<CEffectApplyBehavior id=\"UsedEffect\" refs=\"UsedBehavior UsedValidator\"/>"
        "<CBehaviorBuff id=\"UsedBehavior\" refs=\"UsedValidator UsedButton\"/>"
        "<CValidatorCondition id=\"UsedValidator\" refs=\"UsedRequirement\"/>"
        "<CRequirementAllowUnit id=\"UsedRequirement\" refs=\"UsedButton\"/>"
        "<CButton id=\"UsedButton\"/>"

        "<CUnit id=\"DeadUnit\" refs=\"DeadActor DeadWeapon\"/>"
        "<CActorUnit id=\"DeadActor\" refs=\"DeadModel DeadSound\"/>"
        "<CModel id=\"DeadModel\" refs=\"DeadSound\"/>"
        "<CSound id=\"DeadSound\"/>"
        "<CWeaponLegacy id=\"DeadWeapon\" refs=\"DeadEffect\"/>"
        "<CEffectApplyBehavior id=\"DeadEffect\" refs=\"DeadBehavior DeadValidator\"/>"
        "<CBehaviorBuff id=\"DeadBehavior\" refs=\"DeadValidator DeadButton\"/>"
        "<CValidatorCondition id=\"DeadValidator\" refs=\"DeadRequirement\"/>"
        "<CRequirementAllowUnit id=\"DeadRequirement\" refs=\"DeadButton\"/>"
        "<CButton id=\"DeadButton\"/>"

        "<CWeaponLegacy id=\"PartialWeapon\" refs=\"PartialEffect\"/>"
        "<CEffectDamage id=\"PartialEffect\"/>"

        "<CEffectApplyBehavior id=\"GalaxyRootEffect\" refs=\"GalaxyBehavior\"/>"
        "<CBehaviorBuff id=\"GalaxyBehavior\"/>"

        "<CDataCollectionUnit id=\"ExistingCollection\"><DataRecord Entry=\"Unit,DeadUnit\"/></CDataCollectionUnit>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    QHash<QString, int> indexById;
    QHash<QString, UnusedCandidateInfo> byId;
    for (int i = 0; i < analysis.nodes.size(); ++i)
        indexById.insert(analysis.nodes[i].id, i);
    for (const UnusedCandidateInfo &candidate : analysis.unusedCandidates)
        byId.insert(analysis.nodes[candidate.nodeIndex].id, candidate);

    const QStringList usedChain = {
        QStringLiteral("UsedUnit"), QStringLiteral("UsedActor"), QStringLiteral("UsedModel"),
        QStringLiteral("UsedSound"), QStringLiteral("UsedWeapon"), QStringLiteral("UsedEffect"),
        QStringLiteral("UsedBehavior"), QStringLiteral("UsedValidator"), QStringLiteral("UsedRequirement"),
        QStringLiteral("UsedButton")
    };
    for (const QString &id : usedChain) {
        QVERIFY2(byId.contains(id), qPrintable(id));
        QVERIFY2(byId.value(id).usageState == UsageState::Used
                     || byId.value(id).usageState == UsageState::Blocked,
                 qPrintable(id));
        QVERIFY2(!analysis.possibleUnusedNodeIndices.contains(indexById.value(id)), qPrintable(id));
    }
    QVERIFY(byId.value(QStringLiteral("UsedUnit")).externalReferenceSources.join(QStringLiteral("\n")).contains(QStringLiteral("Objects")));
    QVERIFY(analysis.nodes[indexById.value(QStringLiteral("UsedActor"))].referencedIds.contains(QStringLiteral("UsedEffect")));

    const QStringList deadChain = {
        QStringLiteral("DeadUnit"), QStringLiteral("DeadActor"), QStringLiteral("DeadModel"),
        QStringLiteral("DeadSound"), QStringLiteral("DeadWeapon"), QStringLiteral("DeadEffect"),
        QStringLiteral("DeadBehavior"), QStringLiteral("DeadValidator"), QStringLiteral("DeadRequirement"),
        QStringLiteral("DeadButton")
    };
    QVector<int> rowsToDelete;
    for (const QString &id : deadChain) {
        QVERIFY2(byId.contains(id), qPrintable(id));
        QCOMPARE(byId.value(id).state, CandidateState::Safe);
        QCOMPARE(byId.value(id).usageState, UsageState::UnusedSubgraph);
        rowsToDelete << indexById.value(id);
    }
    QCOMPARE(byId.value(QStringLiteral("DeadUnit")).dataCollectionReferences, 1);

    QCOMPARE(byId.value(QStringLiteral("PartialEffect")).state, CandidateState::Safe);
    QCOMPARE(byId.value(QStringLiteral("PartialEffect")).usageState, UsageState::UnusedSubgraph);
    rowsToDelete << indexById.value(QStringLiteral("PartialEffect"));

    QCOMPARE(byId.value(QStringLiteral("GalaxyRootEffect")).usageState, UsageState::Blocked);
    QVERIFY(byId.value(QStringLiteral("GalaxyRootEffect")).scriptReferences > 0);
    QCOMPARE(byId.value(QStringLiteral("GalaxyBehavior")).usageState, UsageState::Used);

    QString backup;
    QStringList changed;
    int removed = 0;
    int skipped = 0;
    QVERIFY2(analyzer.applySelectedChanges(analysis,
                                           rowsToDelete,
                                           dir.path(),
                                           {},
                                           &backup,
                                           &error,
                                           &changed,
                                           &removed,
                                           &skipped),
             qPrintable(error));

    QFile rewritten(dataPath);
    QVERIFY(rewritten.open(QIODevice::ReadOnly));
    const QString output = QString::fromUtf8(rewritten.readAll());
    for (const QString &id : deadChain)
        QVERIFY2(!output.contains(QStringLiteral("id=\"%1\"").arg(id)), qPrintable(id));
    QVERIFY(output.contains(QStringLiteral("id=\"PartialEffect\"")));
    QVERIFY(output.contains(QStringLiteral("id=\"PartialWeapon\"")));
    QVERIFY(output.contains(QStringLiteral("id=\"UsedUnit\"")));
    QVERIFY(output.contains(QStringLiteral("id=\"GalaxyRootEffect\"")));
    QVERIFY(output.contains(QStringLiteral("DataRecord Entry=\"Unit,DeadUnit\"")));
    QCOMPARE(removed, deadChain.size());
    QCOMPARE(skipped, 1);
}

void CoreTests::unusedDeletionRemovesWholeUnusedChain()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Reachability.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CPlacedUnit id=\"Placement01\" Unit=\"UsedUnit\"/>"
        "<CUnit id=\"UsedUnit\"><WeaponArray Link=\"UsedWeapon\"/></CUnit>"
        "<CWeaponLegacy id=\"UsedWeapon\"><Effect value=\"UsedDamage\"/></CWeaponLegacy>"
        "<CEffectDamage id=\"UsedDamage\"/>"
        "<CAbilEffectTarget id=\"OrphanAbil\"><Effect value=\"OrphanEffect\"/></CAbilEffectTarget>"
        "<CEffectDamage id=\"OrphanEffect\"/>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    QVector<int> rows;
    for (const UnusedCandidateInfo &candidate : analysis.unusedCandidates) {
        const QString id = analysis.nodes[candidate.nodeIndex].id;
        if (id == QStringLiteral("OrphanAbil") || id == QStringLiteral("OrphanEffect"))
            rows.append(candidate.nodeIndex);
    }
    QCOMPARE(rows.size(), 2);

    QString backup;
    QStringList changed;
    int removed = 0;
    int skipped = 0;
    QVERIFY2(analyzer.applySelectedChanges(analysis, rows, dir.path(), {}, &backup, &error, &changed, &removed, &skipped), qPrintable(error));
    QFile output(path);
    QVERIFY(output.open(QIODevice::ReadOnly));
    const QByteArray xml = output.readAll();
    QVERIFY(!xml.contains("OrphanAbil"));
    QVERIFY(!xml.contains("OrphanEffect"));
    QVERIFY(xml.contains("UsedDamage"));
    QCOMPARE(removed, 2);
    QCOMPARE(skipped, 0);
}

void CoreTests::unusedDeletionSkipsPartialChainWithoutFailingBatch()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Reachability.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CAbilEffectTarget id=\"OrphanAbil\"><Effect value=\"OrphanEffect\"/></CAbilEffectTarget>"
        "<CEffectDamage id=\"OrphanEffect\"/>"
        "<CUnit id=\"LonelyUnused\"/>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    QVector<int> rows;
    for (const UnusedCandidateInfo &candidate : analysis.unusedCandidates) {
        const QString id = analysis.nodes[candidate.nodeIndex].id;
        if (id == QStringLiteral("OrphanEffect") || id == QStringLiteral("LonelyUnused"))
            rows.append(candidate.nodeIndex);
    }
    QCOMPARE(rows.size(), 2);

    QString backup;
    QStringList changed;
    int removed = 0;
    int skipped = 0;
    QVERIFY2(analyzer.applySelectedChanges(analysis, rows, dir.path(), {}, &backup, &error, &changed, &removed, &skipped), qPrintable(error));
    QFile output(path);
    QVERIFY(output.open(QIODevice::ReadOnly));
    const QByteArray xml = output.readAll();
    QVERIFY(xml.contains("OrphanEffect"));
    QVERIFY(xml.contains("OrphanAbil"));
    QVERIFY(!xml.contains("LonelyUnused"));
    QCOMPARE(removed, 1);
    QCOMPARE(skipped, 1);
}

void CoreTests::unusedDeletionPreservesDataCollectionLinks()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("Data.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog><CUnit id=\"UnusedUnit\"/><CDataCollectionUnit id=\"ExistingCollection\">"
        "<DataRecord Entry=\"Unit,UnusedUnit\"/></CDataCollectionUnit></Catalog>")));
    FolderAnalyzer analyzer; AnalysisResult analysis; QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    int row = -1;
    for (int index = 0; index < analysis.nodes.size(); ++index)
        if (analysis.nodes[index].id == QStringLiteral("UnusedUnit")) row = index;
    QVERIFY(row >= 0);
    const auto candidate = std::find_if(analysis.unusedCandidates.cbegin(), analysis.unusedCandidates.cend(),
                                        [row](const UnusedCandidateInfo &info) { return info.nodeIndex == row; });
    QVERIFY(candidate != analysis.unusedCandidates.cend());
    QCOMPARE(candidate->state, CandidateState::Safe);
    QCOMPARE(candidate->dataCollectionReferences, 1);
    QString backup; QStringList changed; int removed = 0; int skipped = 0;
    QVERIFY2(analyzer.applySelectedChanges(analysis, {row}, dir.path(), {}, &backup, &error, &changed, &removed, &skipped), qPrintable(error));
    QFile result(path); QVERIFY(result.open(QIODevice::ReadOnly)); const QByteArray xml = result.readAll();
    QVERIFY(!xml.contains("id=\"UnusedUnit\""));
    QVERIFY(xml.contains("Unit,UnusedUnit"));
    QCOMPARE(removed, 1);
}

void CoreTests::editorRuntimeCatalogObjectsAreProtected()
{
    QTemporaryDir dir;
    const QString path = QDir(dir.path()).absoluteFilePath(QStringLiteral("TerrainData.xml"));
    QVERIFY(writeTextFile(path, QByteArrayLiteral(
        "<Catalog>"
        "<CPlacedUnit id=\"Placement01\" Unit=\"UsedUnit\"/>"
        "<CUnit id=\"UsedUnit\"/>"
        "<CUnit id=\"UnusedUnit\"/>"
        "<CTerrain id=\"TerrainBase\" Paint=\"Agria\"/>"
        "<CTerrain id=\"TerrainChild\" parent=\"TerrainBase\" Paint=\"Agria\"/>"
        "<CWater id=\"Agria\"/>"
        "<CLight id=\"AgriaLight\"/>"
        "<CCamera id=\"Dflt\"/>"
        "<CTexture id=\"TerrainDiffuse1\"><Slot value=\"Diffuse\"/></CTexture>"
        "<CTexture id=\"TerrainDiffuse2\"><Slot value=\"Diffuse\"/></CTexture>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    QHash<QString, int> indexById;
    QHash<QString, UnusedCandidateInfo> candidateById;
    for (int i = 0; i < analysis.nodes.size(); ++i)
        indexById.insert(analysis.nodes[i].id, i);
    for (const UnusedCandidateInfo &candidate : analysis.unusedCandidates)
        candidateById.insert(analysis.nodes[candidate.nodeIndex].id, candidate);

    const QStringList protectedIds = {
        QStringLiteral("TerrainBase"),
        QStringLiteral("TerrainChild"),
        QStringLiteral("Agria"),
        QStringLiteral("AgriaLight"),
        QStringLiteral("Dflt"),
        QStringLiteral("TerrainDiffuse1"),
        QStringLiteral("TerrainDiffuse2")
    };
    for (const QString &id : protectedIds) {
        QVERIFY2(candidateById.contains(id), qPrintable(id));
        QCOMPARE(candidateById.value(id).protectedObject, true);
        QCOMPARE(candidateById.value(id).state, CandidateState::Blocked);
        QVERIFY(!analysis.possibleUnusedNodeIndices.contains(indexById.value(id)));
    }
    QCOMPARE(candidateById.value(QStringLiteral("UnusedUnit")).state, CandidateState::Safe);

    QVERIFY(std::none_of(analysis.duplicateContentGroups.cbegin(), analysis.duplicateContentGroups.cend(),
                         [](const DuplicateContentGroup &group) {
                             return group.elementName.compare(QStringLiteral("CTexture"), Qt::CaseInsensitive) == 0
                                 || group.elementName.compare(QStringLiteral("CTerrain"), Qt::CaseInsensitive) == 0;
                         }));

    MergeRequest mergeRequest;
    mergeRequest.keepNodeIndex = indexById.value(QStringLiteral("TerrainDiffuse1"));
    mergeRequest.removeNodeIndices = {indexById.value(QStringLiteral("TerrainDiffuse2"))};
    const MergePreview preview = MergeService().preview(analysis, mergeRequest);
    QVERIFY(!preview.valid);
    QVERIFY(preview.warnings.join(QLatin1Char('\n')).contains(QStringLiteral("editor/runtime catalog object")));

    QVERIFY(std::none_of(analysis.deepCleanupCandidates.cbegin(), analysis.deepCleanupCandidates.cend(),
                         [](const DeepCleanupCandidate &candidate) {
                             return candidate.kind == DeepCleanupKind::RedundantDefaultField
                                 && candidate.label == QStringLiteral("TerrainChild.Paint");
                         }));

    QString backup;
    QStringList changed;
    int removed = 0;
    int skipped = 0;
    QVERIFY2(analyzer.applySelectedChanges(analysis,
                                           analysis.possibleUnusedNodeIndices,
                                           dir.path(),
                                           {},
                                           &backup,
                                           &error,
                                           &changed,
                                           &removed,
                                           &skipped),
             qPrintable(error));

    QFile result(path);
    QVERIFY(result.open(QIODevice::ReadOnly));
    const QByteArray xml = result.readAll();
    QVERIFY(!xml.contains("id=\"UnusedUnit\""));
    QVERIFY(xml.contains("id=\"TerrainBase\""));
    QVERIFY(xml.contains("id=\"TerrainChild\""));
    QVERIFY(xml.contains("id=\"Agria\""));
    QVERIFY(xml.contains("id=\"AgriaLight\""));
    QVERIFY(xml.contains("id=\"Dflt\""));
    QVERIFY(xml.contains("id=\"TerrainDiffuse1\""));
    QVERIFY(xml.contains("id=\"TerrainDiffuse2\""));
    QCOMPARE(removed, 1);
}

void CoreTests::deepCleanupAppliesSafeCandidates()
{
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("GameData")));
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("Assets")));
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("Imported")));
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("Base.SC2Data/UI/Layout")));
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("enUS.SC2Data/LocalizedData")));
    const QString xmlPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/Data.xml"));
    const QString documentInfoPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("DocumentInfo"));
    const QString locPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("enUS.SC2Data/LocalizedData/GameStrings.txt"));
    const QString assetPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Assets/OrphanTexture.dds"));
    const QString modelVariantPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Assets/OrphanAnimClip.m3a"));
    const QString importedXmlPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Imported/OrphanConfig.xml"));
    const QString catalogXmlPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/UnusedCatalog.xml"));
    const QString referencedCardPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("MapCard.jpg"));
    const QString thumbnailPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Fallen_Thumnail_1.jpg"));
    const QString screenshotPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("MapScreenshot_01.jpg"));
    const QString descIndexPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Base.SC2Data/UI/Layout/DescIndex.SC2Layout"));
    const QString minimapPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Minimap.tga"));
    const QString lightingPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("LightingMap.tga"));
    const QString preloadPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("PreloadAssetDB.txt"));
    QVERIFY(writeTextFile(xmlPath, QByteArrayLiteral(
        "<Catalog>"
        "<CActor id=\"Actor\"><Event>Effect,MissingFx</Event><Event>Effect,ExistingFx</Event><On/></CActor>"
        "<CEffectDamage id=\"ExistingFx\"/>"
        "<CUnit id=\"Parent\" LifeMax=\"100\" flag=\"same\"/>"
        "<CUnit id=\"Child\" parent=\"Parent\" LifeMax=\"100\" flag=\"diff\"/>"
        "</Catalog>")));
    QVERIFY(writeTextFile(documentInfoPath, QByteArrayLiteral(
        "<DocInfo><Value>MapCard.jpg</Value><Screenshot><File>MapScreenshot_01.jpg</File></Screenshot></DocInfo>")));
    QVERIFY(writeTextFile(locPath, QByteArrayLiteral("Unit/Name/MissingUnit=Old name\r\nUnit/Name/ExistingFx=Keep\r\n")));
    QVERIFY(writeTextFile(assetPath, QByteArrayLiteral("unused asset bytes")));
    QVERIFY(writeTextFile(modelVariantPath, QByteArrayLiteral("unused model animation bytes")));
    QVERIFY(writeTextFile(importedXmlPath, QByteArrayLiteral("<Config><Flag value=\"1\"/></Config>")));
    QVERIFY(writeTextFile(catalogXmlPath, QByteArrayLiteral("<Catalog><CUnit id=\"CatalogOnly\"/></Catalog>")));
    QVERIFY(writeTextFile(referencedCardPath, QByteArrayLiteral("referenced map card image")));
    QVERIFY(writeTextFile(thumbnailPath, QByteArrayLiteral("editor map thumbnail")));
    QVERIFY(writeTextFile(screenshotPath, QByteArrayLiteral("editor map screenshot")));
    QVERIFY(writeTextFile(descIndexPath, QByteArrayLiteral("<Desc><Include path=\"UI/Layout/UnitFrame1.SC2Layout\"/></Desc>")));
    QVERIFY(writeTextFile(minimapPath, QByteArrayLiteral("editor minimap")));
    QVERIFY(writeTextFile(lightingPath, QByteArrayLiteral("editor lighting")));
    QVERIFY(writeTextFile(preloadPath, QByteArrayLiteral("editor preload asset db")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    auto hasKind = [&](DeepCleanupKind kind) {
        return std::any_of(analysis.deepCleanupCandidates.cbegin(), analysis.deepCleanupCandidates.cend(),
                           [kind](const DeepCleanupCandidate &candidate) {
                               return candidate.kind == kind && candidate.state == CandidateState::Safe;
                           });
    };
    QVERIFY(hasKind(DeepCleanupKind::UnusedAsset));
    QVERIFY(hasKind(DeepCleanupKind::LocalizationEntry));
    QVERIFY(hasKind(DeepCleanupKind::RedundantDefaultField));
    QVERIFY(hasKind(DeepCleanupKind::BrokenActorEvent));
    QVERIFY(std::any_of(analysis.deepCleanupCandidates.cbegin(), analysis.deepCleanupCandidates.cend(),
                        [&](const DeepCleanupCandidate &candidate) {
                            return candidate.kind == DeepCleanupKind::UnusedAsset
                                && candidate.filePath == modelVariantPath;
                        }));
    QVERIFY(std::any_of(analysis.deepCleanupCandidates.cbegin(), analysis.deepCleanupCandidates.cend(),
                        [&](const DeepCleanupCandidate &candidate) {
                            return candidate.kind == DeepCleanupKind::UnusedAsset
                                && candidate.filePath == importedXmlPath;
                        }));
    for (const DeepCleanupCandidate &candidate : analysis.deepCleanupCandidates) {
        QCOMPARE_NE(candidate.filePath, catalogXmlPath);
        QCOMPARE_NE(QFileInfo(candidate.filePath).fileName(), QStringLiteral("Minimap.tga"));
        QCOMPARE_NE(QFileInfo(candidate.filePath).fileName(), QStringLiteral("LightingMap.tga"));
        QCOMPARE_NE(QFileInfo(candidate.filePath).fileName(), QStringLiteral("PreloadAssetDB.txt"));
        QCOMPARE_NE(QFileInfo(candidate.filePath).fileName(), QStringLiteral("DescIndex.SC2Layout"));
        QCOMPARE_NE(QFileInfo(candidate.filePath).fileName(), QStringLiteral("MapCard.jpg"));
        QCOMPARE_NE(QFileInfo(candidate.filePath).fileName(), QStringLiteral("Fallen_Thumnail_1.jpg"));
        QCOMPARE_NE(QFileInfo(candidate.filePath).fileName(), QStringLiteral("MapScreenshot_01.jpg"));
    }

    QVector<int> selected;
    for (const DeepCleanupCandidate &candidate : analysis.deepCleanupCandidates)
        if (candidate.state == CandidateState::Safe && candidate.recommended && candidate.action != DeepCleanupAction::ReportOnly)
            selected.append(candidate.index);
    QVERIFY(!selected.isEmpty());

    const DeepCleanupApplyResult applied = DeepCleanupService().apply(analysis, selected, dir.path(), true);
    QVERIFY2(applied.success, qPrintable(applied.error));
    QVERIFY2(QFileInfo::exists(applied.backupFolder), qPrintable(applied.backupFolder));
    QVERIFY(applied.filesDeleted >= 1);
    QVERIFY(applied.textLinesRemoved >= 1);
    QVERIFY(applied.xmlAttributesRemoved >= 1);
    QVERIFY(applied.xmlNodesRemoved >= 1);
    QVERIFY(!QFileInfo::exists(assetPath));
    QVERIFY(!QFileInfo::exists(modelVariantPath));
    QVERIFY(!QFileInfo::exists(importedXmlPath));
    QVERIFY(QFileInfo::exists(catalogXmlPath));
    QVERIFY(QFileInfo::exists(referencedCardPath));
    QVERIFY(QFileInfo::exists(thumbnailPath));
    QVERIFY(QFileInfo::exists(screenshotPath));
    QVERIFY(QFileInfo::exists(descIndexPath));
    QVERIFY(QFileInfo::exists(minimapPath));
    QVERIFY(QFileInfo::exists(lightingPath));
    QVERIFY(QFileInfo::exists(preloadPath));

    QFile xmlFile(xmlPath);
    QVERIFY(xmlFile.open(QIODevice::ReadOnly));
    const QByteArray xml = xmlFile.readAll();
    QVERIFY(xml.contains("Effect,MissingFx"));
    QVERIFY(xml.contains("Effect,ExistingFx"));
    QVERIFY(!xml.contains("id=\"Child\" parent=\"Parent\" LifeMax=\"100\""));

    QFile locFile(locPath);
    QVERIFY(locFile.open(QIODevice::ReadOnly));
    const QByteArray loc = locFile.readAll();
    QVERIFY(!loc.contains("MissingUnit"));
    QVERIFY(loc.contains("ExistingFx"));
}

void CoreTests::deepCleanupRemovesStructurallyInvalidActorEvents()
{
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("GameData")));
    const QString xmlPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/ActorData.xml"));
    QVERIFY(writeTextFile(xmlPath, QByteArrayLiteral(
        "<Catalog>"
        "<CActorUnit id=\"BrokenActor\">"
        "<On index=\"0\" Terms=\"UnitBirth.BrokenActor\"/>"
        "<On index=\"1\" Send=\"Create\"/>"
        "<On index=\"2\"/>"
        "<On index=\"3\" removed=\"1\"/>"
        "<On index=\"4\" Terms=\"UnitBirth.BrokenActor\" Send=\"Create\"/>"
        "<Events><On index=\"5\" Terms=\"UnitBirth.NestedBroken\"/></Events>"
        "</CActorUnit>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    QVector<int> selected;
    for (const DeepCleanupCandidate &candidate : analysis.deepCleanupCandidates) {
        if (candidate.kind == DeepCleanupKind::BrokenActorEvent
            && candidate.state == CandidateState::Safe
            && candidate.recommended) {
            selected.append(candidate.index);
        }
    }
    QCOMPARE(selected.size(), 4);

    const DeepCleanupApplyResult applied = DeepCleanupService().apply(analysis, selected, dir.path(), true);
    QVERIFY2(applied.success, qPrintable(applied.error));
    QCOMPARE(applied.xmlNodesRemoved, 4);

    QFile result(xmlPath);
    QVERIFY(result.open(QIODevice::ReadOnly));
    const QByteArray xml = result.readAll();
    QVERIFY(!xml.contains("index=\"0\" Terms=\"UnitBirth.BrokenActor\""));
    QVERIFY(!xml.contains("index=\"1\" Send=\"Create\""));
    QVERIFY(!xml.contains("index=\"2\"/>"));
    QVERIFY(!xml.contains("index=\"5\" Terms=\"UnitBirth.NestedBroken\""));
    QVERIFY(xml.contains("index=\"3\" removed=\"1\""));
    QVERIFY(xml.contains("index=\"4\" Terms=\"UnitBirth.BrokenActor\" Send=\"Create\""));
}

void CoreTests::deepCleanupPlanningFailureLeavesOriginalsByteIdentical()
{
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("GameData")));
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("enUS.SC2Data/LocalizedData")));
    const QString localizationPath = QDir(dir.path()).absoluteFilePath(
        QStringLiteral("enUS.SC2Data/LocalizedData/GameStrings.txt"));
    const QString xmlPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/UnitData.xml"));
    const QByteArray localizationOriginal = QByteArrayLiteral("Unit/Name/RemoveMe=Old\r\nUnit/Name/KeepMe=Keep\r\n");
    const QByteArray xmlOriginal = QByteArrayLiteral("<Catalog><CUnit id=\"KeepMe\"/></Catalog>");
    QVERIFY(writeTextFile(localizationPath, localizationOriginal));
    QVERIFY(writeTextFile(xmlPath, xmlOriginal));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    QCOMPARE(analysis.completeness, AnalysisCompleteness::Complete);

    DeepCleanupCandidate lineRemoval;
    lineRemoval.index = 0;
    lineRemoval.state = CandidateState::Safe;
    lineRemoval.action = DeepCleanupAction::RemoveTextLine;
    lineRemoval.filePath = localizationPath;
    lineRemoval.lineNumber = 0;

    DeepCleanupCandidate invalidXmlRemoval;
    invalidXmlRemoval.index = 1;
    invalidXmlRemoval.state = CandidateState::Safe;
    invalidXmlRemoval.action = DeepCleanupAction::RemoveXmlNode;
    invalidXmlRemoval.filePath = xmlPath;
    invalidXmlRemoval.xmlLocation = QStringLiteral("/Catalog[1]/CUnit[99]");
    analysis.deepCleanupCandidates = {lineRemoval, invalidXmlRemoval};

    const DeepCleanupApplyResult applied = DeepCleanupService().apply(analysis, {0, 1}, dir.path(), true);
    QVERIFY(!applied.success);
    QVERIFY(applied.error.contains(QStringLiteral("Unable to locate XML cleanup node")));

    QFile localization(localizationPath);
    QVERIFY(localization.open(QIODevice::ReadOnly));
    QCOMPARE(localization.readAll(), localizationOriginal);
    QFile xml(xmlPath);
    QVERIFY(xml.open(QIODevice::ReadOnly));
    QCOMPARE(xml.readAll(), xmlOriginal);
}

void CoreTests::binaryAssetReferencesProtectImports()
{
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("GameData")));
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("Assets")));
    const QString xmlPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/ModelData.xml"));
    const QString modelPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Assets/Model.m3"));
    const QString usedPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Assets/Used.dds"));
    const QString unusedPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Assets/Unused.dds"));

    QVERIFY(writeTextFile(xmlPath, QByteArrayLiteral("<Catalog><CModel id=\"Model\" File=\"Assets/Model.m3\"/></Catalog>")));
    QByteArray modelBytes;
    modelBytes.append('\0');
    modelBytes.append("Assets\\Used.dds");
    modelBytes.append('\0');
    QVERIFY(writeTextFile(modelPath, modelBytes));
    QVERIFY(writeTextFile(usedPath, QByteArrayLiteral("used texture")));
    QVERIFY(writeTextFile(unusedPath, QByteArrayLiteral("unused texture")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    bool usedTextureWasOfferedForDeletion = false;
    bool unusedTextureWasOfferedForDeletion = false;
    for (const DeepCleanupCandidate &candidate : analysis.deepCleanupCandidates) {
        if (candidate.kind != DeepCleanupKind::UnusedAsset)
            continue;
        if (candidate.label.endsWith(QStringLiteral("Used.dds")))
            usedTextureWasOfferedForDeletion = true;
        if (candidate.label.endsWith(QStringLiteral("Unused.dds")))
            unusedTextureWasOfferedForDeletion = true;
    }
    QVERIFY(!usedTextureWasOfferedForDeletion);
    QVERIFY(unusedTextureWasOfferedForDeletion);
}

void CoreTests::standaloneModExternalConsumersAreProtected()
{
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("GameData")));
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("Assets")));
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/UnitData.xml")),
                          QByteArrayLiteral("<Catalog><CUnit id=\"ExportedUnit\"/></Catalog>")));
    QVERIFY(writeTextFile(QDir(dir.path()).absoluteFilePath(QStringLiteral("Assets/Exported.dds")),
                          QByteArrayLiteral("external texture")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));
    analysis.externalConsumersUnknown = true;
    applyExternalConsumerSafety(&analysis);

    QVERIFY(analysis.possibleUnusedNodeIndices.isEmpty());
    QVERIFY(!analysis.unusedCandidates.isEmpty());
    for (const UnusedCandidateInfo &candidate : analysis.unusedCandidates)
        QVERIFY(candidate.state != CandidateState::Safe);

    bool protectedAsset = false;
    for (const DeepCleanupCandidate &candidate : analysis.deepCleanupCandidates) {
        if (candidate.kind == DeepCleanupKind::UnusedAsset
            && candidate.label.endsWith(QStringLiteral("Exported.dds"))) {
            protectedAsset = true;
            QCOMPARE(candidate.action, DeepCleanupAction::ReportOnly);
            QCOMPARE(candidate.state, CandidateState::Risky);
            QVERIFY(!candidate.recommended);
        }
    }
    QVERIFY(protectedAsset);

    UnitFamily family;
    family.rootId = QStringLiteral("ExportedUnit");
    family.rootNodeIndex = 0;
    family.objects.append({0, UnitFamilyRole::Unit, QStringLiteral("High"), QString()});
    const RenamePlan rename = StandardNamePlanner().plan(analysis, family, QStringLiteral("RenamedUnit"));
    QVERIFY(!rename.items.isEmpty());
    QVERIFY(rename.items.first().blocked);
    QVERIFY(!rename.items.first().selected);

    analysis.externalConsumersUnknown = false;
    const RenamePlan closedProjectRename = StandardNamePlanner().plan(analysis, family, QStringLiteral("RenamedUnit"));
    QVERIFY(closedProjectRename.valid);
    QVERIFY(!closedProjectRename.items.first().blocked);
    QVERIFY(closedProjectRename.items.first().selected);
}

void CoreTests::largeDataCollectionPlansRequireExplicitReview()
{
    UnitFamily smallFamily;
    smallFamily.rootId = QStringLiteral("Small");
    smallFamily.objects.resize(10);
    QVERIFY(assessDataCollectionScale({smallFamily}).automaticBatchAllowed);

    UnitFamily largeFamily;
    largeFamily.rootId = QStringLiteral("Large");
    largeFamily.objects.resize(20001);
    const DataCollectionScaleAssessment assessment = assessDataCollectionScale({largeFamily});
    QVERIFY(!assessment.automaticBatchAllowed);
    QCOMPARE(assessment.totalMemberships, qsizetype(20001));
    QVERIFY(assessment.reason.contains(QStringLiteral("explicit review")));
    QVERIFY(assessDataCollectionScale({largeFamily}, true).automaticBatchAllowed);
}

void CoreTests::deepCleanupRemovesRedundantInheritedXmlNodes()
{
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("GameData")));
    const QString xmlPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/UnitData.xml"));
    QVERIFY(writeTextFile(xmlPath, QByteArrayLiteral(
        "<Catalog>"
        "<CUnit id=\"Parent\"><LifeMax value=\"100\"/><EnergyMax value=\"50\"/></CUnit>"
        "<CUnit id=\"Child\" parent=\"Parent\"><LifeMax value=\"100\"/><EnergyMax value=\"50\"/><Cost value=\"50\"/></CUnit>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    QVector<int> selected;
    for (const DeepCleanupCandidate &candidate : analysis.deepCleanupCandidates) {
        if (candidate.kind == DeepCleanupKind::RedundantDefaultNode
            && candidate.state == CandidateState::Safe
            && candidate.recommended) {
            selected.append(candidate.index);
        }
    }
    QCOMPARE(selected.size(), 2);

    const DeepCleanupApplyResult applied = DeepCleanupService().apply(analysis, selected, dir.path(), true);
    QVERIFY2(applied.success, qPrintable(applied.error));
    QCOMPARE(applied.xmlNodesRemoved, 2);

    QFile result(xmlPath);
    QVERIFY(result.open(QIODevice::ReadOnly));
    const QByteArray xml = result.readAll();
    QCOMPARE(xml.count("<Life"), 1);
    QCOMPARE(xml.count("<EnergyMax"), 1);
    QVERIFY(xml.contains("<Cost"));
}

void CoreTests::deepCleanupReportsAssetAndTriggerOptimization()
{
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("Assets")));
    const QString assetA = QDir(dir.path()).absoluteFilePath(QStringLiteral("Assets/A.dds"));
    const QString assetB = QDir(dir.path()).absoluteFilePath(QStringLiteral("Assets/B.dds"));
    const QString script = QDir(dir.path()).absoluteFilePath(QStringLiteral("MapScript.galaxy"));
    QVERIFY(writeTextFile(assetA, QByteArrayLiteral("same bytes")));
    QVERIFY(writeTextFile(assetB, QByteArrayLiteral("same bytes")));
    QVERIFY(writeTextFile(script, QByteArrayLiteral(
        "void HotLoop() {\n"
        "    TriggerAddEventTimePeriodic(null, 0.125);\n"
        "    UnitGroupLoopBegin(g);\n"
        "}\n")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    bool assetAudit = false;
    bool triggerAudit = false;
    for (const DeepCleanupCandidate &candidate : analysis.deepCleanupCandidates) {
        if (candidate.kind == DeepCleanupKind::AssetAudit) {
            assetAudit = true;
            QCOMPARE(candidate.action, DeepCleanupAction::ReportOnly);
            QCOMPARE(candidate.state, CandidateState::Risky);
        }
        if (candidate.kind == DeepCleanupKind::TriggerPerformance) {
            triggerAudit = true;
            QCOMPARE(candidate.action, DeepCleanupAction::ReportOnly);
            QCOMPARE(candidate.state, CandidateState::Risky);
        }
    }
    QVERIFY(assetAudit);
    QVERIFY(triggerAudit);
}

void CoreTests::dependencyUsageReportExportsRealUsagePaths()
{
    AnalysisResult analysis;
    analysis.rootFolder = QStringLiteral("C:/Maps/TestMap.SC2Components");
    analysis.externalConsumersUnknown = true;
    analysis.scannedFiles = {
        {QStringLiteral("C:/Maps/TestMap.SC2Components/DocumentInfo"), false, false, 128},
        {QStringLiteral("C:/Maps/TestMap.SC2Components/Mods/Void.SC2Mod/Assets/Textures/Dep.dds"), false, false, 64}
    };

    DataNode localUnit;
    localUnit.sourceFile = QStringLiteral("GameData/UnitData.xml");
    localUnit.elementName = QStringLiteral("CUnit");
    localUnit.id = QStringLiteral("LocalUnit");
    localUnit.referencedIds = {QStringLiteral("DepWeapon"), QStringLiteral("MissingExternal")};

    DataNode localEffect;
    localEffect.sourceFile = QStringLiteral("GameData/EffectData.xml");
    localEffect.elementName = QStringLiteral("CEffectDamage");
    localEffect.id = QStringLiteral("LocalEffect");
    localEffect.referencedIds = {QStringLiteral("DepBehavior")};

    DataNode dependencyWeapon;
    dependencyWeapon.sourceFile = QStringLiteral("Mods/Void.SC2Mod/Base.SC2Data/GameData/WeaponData.xml");
    dependencyWeapon.elementName = QStringLiteral("CWeaponLegacy");
    dependencyWeapon.id = QStringLiteral("DepWeapon");

    DataNode dependencyBehavior;
    dependencyBehavior.sourceFile = QStringLiteral("Mods/Void.SC2Mod/Base.SC2Data/GameData/BehaviorData.xml");
    dependencyBehavior.elementName = QStringLiteral("CBehaviorBuff");
    dependencyBehavior.id = QStringLiteral("DepBehavior");
    dependencyBehavior.referencedIds = {QStringLiteral("DepValidator")};

    DataNode dependencyValidator;
    dependencyValidator.sourceFile = QStringLiteral("Mods/Void.SC2Mod/Base.SC2Data/GameData/ValidatorData.xml");
    dependencyValidator.elementName = QStringLiteral("CValidatorUnitCompare");
    dependencyValidator.id = QStringLiteral("DepValidator");

    DataNode unusedDependencyRequirement;
    unusedDependencyRequirement.sourceFile = QStringLiteral("Mods/Void.SC2Mod/Base.SC2Data/GameData/RequirementData.xml");
    unusedDependencyRequirement.elementName = QStringLiteral("CRequirement");
    unusedDependencyRequirement.id = QStringLiteral("UnusedRequirement");

    analysis.nodes = {localUnit, localEffect, dependencyWeapon, dependencyBehavior,
                      dependencyValidator, unusedDependencyRequirement};

    const sc2dh::DependencyUsageReportBuilder builder;
    const sc2dh::DependencyUsageReport report = builder.build(analysis);
    QCOMPARE(report.dependencies.size(), 1);
    const sc2dh::DependencyUsageEntry &entry = report.dependencies.front();
    QCOMPARE(entry.path, QStringLiteral("Mods/Void.SC2Mod"));
    QCOMPARE(entry.usedObjectsByType.value(QStringLiteral("CWeaponLegacy")), 1);
    QCOMPARE(entry.usedObjectsByType.value(QStringLiteral("CBehaviorBuff")), 1);
    QCOMPARE(entry.usedObjectsByType.value(QStringLiteral("CValidatorUnitCompare")), 1);
    QCOMPARE(entry.usedObjectsByType.value(QStringLiteral("CRequirement")), 0);
    QCOMPARE(entry.availableObjectsByType.value(QStringLiteral("CRequirement")), 1);
    QVERIFY(entry.directLocalUsers.join(QStringLiteral("\n")).contains(QStringLiteral("CUnit(LocalUnit) -> CWeaponLegacy(DepWeapon)")));
    QVERIFY(entry.usageChains.join(QStringLiteral("\n")).contains(QStringLiteral("CEffectDamage(LocalEffect) -> CBehaviorBuff(DepBehavior)")));
    QVERIFY(entry.usageChains.join(QStringLiteral("\n")).contains(QStringLiteral("CEffectDamage(LocalEffect) -> CBehaviorBuff(DepBehavior) -> CValidatorUnitCompare(DepValidator)")));
    QVERIFY(entry.unresolvedExternalIds.contains(QStringLiteral("MissingExternal")));
    QVERIFY(entry.possibleImportFiles.join(QStringLiteral("\n")).contains(QStringLiteral("Mods/Void.SC2Mod/Assets/Textures/Dep.dds")));
    QVERIFY(report.unknownProvenanceIds.contains(QStringLiteral("MissingExternal")));

    const QJsonObject json = builder.toJson(report);
    const QJsonArray dependencies = json.value(QStringLiteral("dependencies")).toArray();
    QCOMPARE(dependencies.size(), 1);
    const QJsonObject dependency = dependencies.first().toObject();
    QCOMPARE(dependency.value(QStringLiteral("path")).toString(), QStringLiteral("Mods/Void.SC2Mod"));
    QCOMPARE(dependency.value(QStringLiteral("usedObjectsByType")).toObject().value(QStringLiteral("CRequirement")).toInt(), 0);
    QCOMPARE(dependency.value(QStringLiteral("availableObjectsByType")).toObject().value(QStringLiteral("CRequirement")).toInt(), 1);
    bool jsonHasLocalUnit = false;
    for (const QJsonValue &value : dependency.value(QStringLiteral("directLocalUsers")).toArray())
        jsonHasLocalUnit = jsonHasLocalUnit || value.toString().contains(QStringLiteral("LocalUnit"));
    QVERIFY(jsonHasLocalUnit);
    QVERIFY(dependency.value(QStringLiteral("unresolvedExternalIds")).toArray().contains(QStringLiteral("MissingExternal")));

    const QString text = builder.toText(report);
    QVERIFY(text.contains(QStringLiteral("Dependency Usage Report")));
    QVERIFY(text.contains(QStringLiteral("Mods/Void.SC2Mod")));
    QVERIFY(text.contains(QStringLiteral("Unknown provenance IDs: MissingExternal")));
    QVERIFY(text.contains(QStringLiteral("Dependency cleanup is report-only")));

    QTemporaryDir exportDir;
    QVERIFY(exportDir.isValid());
    QString error;
    const QString jsonPath = QDir(exportDir.path()).absoluteFilePath(QStringLiteral("dependency_report.json"));
    const QString textPath = QDir(exportDir.path()).absoluteFilePath(QStringLiteral("dependency_report.txt"));
    QVERIFY2(builder.writeJson(jsonPath, report, &error), qPrintable(error));
    QVERIFY2(builder.writeText(textPath, report, &error), qPrintable(error));
    QFile jsonFile(jsonPath);
    QVERIFY(jsonFile.open(QIODevice::ReadOnly));
    QVERIFY(QString::fromUtf8(jsonFile.readAll()).contains(QStringLiteral("\"dependencies\"")));
    QFile textFile(textPath);
    QVERIFY(textFile.open(QIODevice::ReadOnly));
    QVERIFY(QString::fromUtf8(textFile.readAll()).contains(QStringLiteral("Dependency Usage Report")));
}

void CoreTests::mapPerformanceAnalyzerBuildsEstimatedStaticRiskHeatmap()
{
    const QByteArray objects = QByteArrayLiteral(
        "ObjectDoodad { Id = 71 Name = \"LeftTree\" Type = \"TreeVisual\" Position = (10, 10, 0) }\n"
        "ObjectDoodad { Id = 72 Name = \"LeftRock\" Type = \"RockVisual\" Position = (20, 10, 0) }\n"
        "ObjectUnit { Id = 73 Name = \"RightMarine\" Type = \"Marine\" Position = (110, 10, 0) }\n"
        "ObjectDestructible { Id = 74 Name = \"RightDebris\" Type = \"DebrisDestructible\" Position = (120, 10, 0) }\n");

    AnalysisResult analysis;
    analysis.rootFolder = QStringLiteral("C:/Maps/Perf.SC2Components");
    analysis.scannedFiles = {
        {QStringLiteral("Assets/TreeVisual.m3"), false, false, 2 * 1024 * 1024},
        {QStringLiteral("scripts/Perf.galaxy"), false, false, 512}
    };

    DataNode tree;
    tree.sourceFile = QStringLiteral("GameData/ActorData.xml");
    tree.elementName = QStringLiteral("CActorModel");
    tree.id = QStringLiteral("TreeVisual");
    tree.referencedIds = {QStringLiteral("TreeModel")};

    DataNode treeModel;
    treeModel.sourceFile = QStringLiteral("GameData/ModelData.xml");
    treeModel.elementName = QStringLiteral("CModel");
    treeModel.id = QStringLiteral("TreeModel");

    DataNode marine;
    marine.sourceFile = QStringLiteral("GameData/UnitData.xml");
    marine.elementName = QStringLiteral("CUnit");
    marine.id = QStringLiteral("Marine");
    marine.referencedIds = {QStringLiteral("MarineActor")};

    DataNode marineActor;
    marineActor.sourceFile = QStringLiteral("GameData/ActorData.xml");
    marineActor.elementName = QStringLiteral("CActorUnit");
    marineActor.id = QStringLiteral("MarineActor");

    analysis.nodes = {tree, treeModel, marine, marineActor};

    DeepCleanupCandidate periodic;
    periodic.kind = DeepCleanupKind::TriggerPerformance;
    periodic.filePath = QStringLiteral("scripts/Perf.galaxy");
    periodic.lineNumber = 12;
    periodic.reason = QStringLiteral("Periodic timer below 0.5s in trigger/Galaxy code.");
    DeepCleanupCandidate scan;
    scan.kind = DeepCleanupKind::TriggerPerformance;
    scan.filePath = QStringLiteral("scripts/Perf.galaxy");
    scan.lineNumber = 20;
    scan.reason = QStringLiteral("Unit-group or region scan in trigger/Galaxy code.");
    analysis.deepCleanupCandidates = {periodic, scan};

    sc2dh::perf::MapPerformanceOptions options;
    options.columns = 2;
    options.rows = 1;
    const sc2dh::perf::MapPerformanceReport report =
        sc2dh::perf::MapPerformanceAnalyzer().buildReport(objects, analysis, options);

    QCOMPARE(report.cells.size(), 2);
    const sc2dh::perf::MapPerformanceCell &left = report.cells.at(0);
    const sc2dh::perf::MapPerformanceCell &right = report.cells.at(1);
    QCOMPARE(left.doodadCount, 2);
    QCOMPARE(left.unitCount, 0);
    QVERIFY(left.uniqueActorModelCount >= 1);
    QVERIFY(left.linkedAssetBytes >= qint64(2 * 1024 * 1024));
    QVERIFY(left.reasons.join(QStringLiteral("\n")).contains(QStringLiteral("Doodad Density")));
    QVERIFY(left.reasons.join(QStringLiteral("\n")).contains(QStringLiteral("Trigger CPU Risk")));
    QVERIFY(left.relatedObjects.join(QStringLiteral("\n")).contains(QStringLiteral("LeftTree")));
    QVERIFY(left.relatedFiles.join(QStringLiteral("\n")).contains(QStringLiteral("TreeVisual.m3")));
    QVERIFY(left.triggerLines.join(QStringLiteral("\n")).contains(QStringLiteral("scripts/Perf.galaxy:12")));
    QCOMPARE(left.scoreLabel, QStringLiteral("Estimated Static Risk"));
    QVERIFY(!left.scoreLabel.contains(QStringLiteral("FPS"), Qt::CaseInsensitive));
    QVERIFY(left.combinedRiskScore > 0.0);

    QCOMPARE(right.doodadCount, 0);
    QCOMPARE(right.unitCount, 2);
    QCOMPARE(right.destructibleCount, 1);
    QVERIFY(right.uniqueActorModelCount >= 1);
    QVERIFY(right.reasons.join(QStringLiteral("\n")).contains(QStringLiteral("Units")));
    QVERIFY(right.relatedObjects.join(QStringLiteral("\n")).contains(QStringLiteral("RightMarine")));
    QCOMPARE(right.periodicTimerCount, 1);
    QCOMPARE(right.unitGroupScanCount, 1);
}

void CoreTests::readsRealSc2RegionXmlAndPreservesGeometry()
{
    const QByteArray regions = QByteArrayLiteral(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<Regions>"
        "<region id=\"17\"><name value=\"Spawn\"/><invisible/>"
        "<shape type=\"circle\"><center value=\"10,20\"/><radius value=\"5\"/></shape></region>"
        "<region id=\"42\"><name value=\"Spawn\"/>"
        "<shape type=\"rect\"><quad value=\"30,40,50,70\"/></shape></region>"
        "<region id=\"77\"><name value=\"Boss Floors\"/>"
        "<shape type=\"rect\"><quad value=\"0,0,10,10\"/></shape>"
        "<shape type=\"rect\"><quad value=\"30,0,40,10\"/></shape></region>"
        "<region id=\"88\"><name value=\"Ramp\"/>"
        "<shape type=\"diamond\"><center value=\"100,200\"/><width value=\"8\"/><height value=\"4\"/></shape></region>"
        "</Regions>");

    const sc2dh::region::RegionReadResult parsed = sc2dh::region::MapRegionRepository().parse(regions);
    QVERIFY2(parsed.success, qPrintable(parsed.errors.join(QStringLiteral("; "))));
    QVERIFY2(parsed.complete, qPrintable(parsed.warnings.join(QStringLiteral("; "))));
    QCOMPARE(parsed.regions.size(), 4);
    QCOMPARE(parsed.regions.at(0).id, QStringLiteral("17"));
    QCOMPARE(parsed.regions.at(0).name, QStringLiteral("Spawn [Region #17]"));
    QCOMPARE(parsed.regions.at(0).geometry.kind, sc2dh::region::RegionShapeKind::Circle);
    QCOMPARE(parsed.regions.at(0).geometry.classify(10.0, 20.0), sc2dh::region::SpatialRelation::Inside);
    QCOMPARE(parsed.regions.at(0).geometry.classify(15.0, 20.0), sc2dh::region::SpatialRelation::Boundary);
    QCOMPARE(parsed.regions.at(0).geometry.classify(16.0, 20.0), sc2dh::region::SpatialRelation::Outside);
    QVERIFY(parsed.regions.at(0).markers.contains(QStringLiteral("invisible")));
    QCOMPARE(parsed.regions.at(1).name, QStringLiteral("Spawn [Region #42]"));
    QCOMPARE(parsed.regions.at(1).geometry.kind, sc2dh::region::RegionShapeKind::Rectangle);
    QCOMPARE(parsed.regions.at(1).geometry.bounds.xMin, 30.0);
    QCOMPARE(parsed.regions.at(1).geometry.bounds.yMax, 70.0);
    QCOMPARE(parsed.regions.at(2).geometry.kind, sc2dh::region::RegionShapeKind::Composite);
    QCOMPARE(parsed.regions.at(2).geometry.components.size(), 2);
    QCOMPARE(parsed.regions.at(2).geometry.classify(5.0, 5.0), sc2dh::region::SpatialRelation::Inside);
    QCOMPARE(parsed.regions.at(2).geometry.classify(35.0, 5.0), sc2dh::region::SpatialRelation::Inside);
    QCOMPARE(parsed.regions.at(2).geometry.classify(20.0, 5.0), sc2dh::region::SpatialRelation::Outside);
    const auto &diamond = parsed.regions.at(3).geometry;
    QCOMPARE(diamond.kind, sc2dh::region::RegionShapeKind::Polygon);
    QCOMPARE(diamond.rawType, QStringLiteral("diamond"));
    QCOMPARE(diamond.points.size(), 4);
    QCOMPARE(diamond.bounds.xMin, 96.0);
    QCOMPARE(diamond.bounds.xMax, 104.0);
    QCOMPARE(diamond.bounds.yMin, 198.0);
    QCOMPARE(diamond.bounds.yMax, 202.0);
    QCOMPARE(diamond.classify(100.0, 200.0), sc2dh::region::SpatialRelation::Inside);
    QCOMPARE(diamond.classify(104.0, 200.0), sc2dh::region::SpatialRelation::Boundary);
    QCOMPARE(diamond.classify(103.0, 201.0), sc2dh::region::SpatialRelation::Outside);
}

void CoreTests::realMapRegionReader()
{
    const QStringList candidates{
        QStringLiteral("C:/Program Files (x86)/StarCraft II/Maps/Кампания_Империя_KSP_Миссия_1_OPRIMIzATION.SC2Map"),
        QStringLiteral("E:/SK2/SC1ToSC2Converter/local-data/bank-debug/input/NydusConspiracy-current.SC2Map"),
        QStringLiteral("E:/SK2/SC1ToSC2Converter/out/StealTheBeacon_R666.SC2Map"),
        QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(QStringLiteral("../../../logs/DecorSampleSource.SC2Map"))
    };
    for (const QString &candidate : candidates) {
        if (!QFileInfo::exists(candidate))
            continue;

        const QString mapPath = QFileInfo(candidate).absoluteFilePath();
        Sc2Archive archive;
        QString error;
        if (!archive.load(mapPath, &error))
            continue;

        QString regionsEntry;
        QString objectsEntry;
        for (const QString &entry : archive.allEntries()) {
            const QString normalized = QDir::cleanPath(entry).replace('\\', '/');
            if (normalized.compare(QStringLiteral("Regions"), Qt::CaseInsensitive) == 0) {
                regionsEntry = entry;
            } else if (normalized.compare(QStringLiteral("Objects"), Qt::CaseInsensitive) == 0) {
                objectsEntry = entry;
            }
        }

        // A real map without this component is not a failed region parser test;
        // continue looking for the next available real map fixture.
        if (regionsEntry.isEmpty())
            continue;

        QByteArray bytes;
        QVERIFY2(archive.readEntry(regionsEntry, &bytes, &error), qPrintable(error));
        const auto parsed = sc2dh::region::MapRegionRepository().parse(bytes, mapPath + QStringLiteral("::") + regionsEntry);
        QVERIFY2(parsed.success, qPrintable(parsed.errors.join(QStringLiteral("; "))));
        QVERIFY2(parsed.complete, qPrintable(parsed.warnings.join(QStringLiteral("; "))));
        QVERIFY(!parsed.regions.isEmpty());
        for (const auto &region : parsed.regions) {
            QVERIFY(!region.id.isEmpty());
            QVERIFY(!region.name.isEmpty());
            QVERIFY(region.geometry.supported);
            QVERIFY(region.geometry.bounds.valid);
        }
        if (!objectsEntry.isEmpty()) {
            QByteArray objectsBytes;
            QVERIFY2(archive.readEntry(objectsEntry, &objectsBytes, &error), qPrintable(error));
            QStringList objectWarnings;
            const QVector<sc2dh::decor::DoodadPlacement> doodads =
                sc2dh::decor::DecorationStreamingPlanner().parseObjects(objectsBytes, &objectWarnings);
            QVERIFY2(!doodads.isEmpty(), qPrintable(objectWarnings.join(QStringLiteral("; "))));
        }
        return;
    }

    QSKIP("No locally available real SC2Map fixture contains a Regions component.");
}

void CoreTests::malformedOrUnsupportedRegionIsFailClosed()
{
    const auto malformed = sc2dh::region::MapRegionRepository().parse(
        QByteArrayLiteral("<Regions><region id=\"1\"></Regions>"));
    QVERIFY(!malformed.success);
    QVERIFY(!malformed.complete);
    QVERIFY(!malformed.errors.isEmpty());

    const auto unsupported = sc2dh::region::MapRegionRepository().parse(QByteArrayLiteral(
        "<Regions><region id=\"9\"><name value=\"Spline\"/>"
        "<shape type=\"bezier\"><control value=\"1,2,3,4\"/></shape></region></Regions>"));
    QVERIFY(unsupported.success);
    QVERIFY(!unsupported.complete);
    QCOMPARE(unsupported.regions.size(), 1);
    QVERIFY(!unsupported.regions.front().geometry.supported);
    QVERIFY(!unsupported.warnings.isEmpty());
}

void CoreTests::mapPreviewParsesTerrainAndRejectsMalformedHeightData()
{
    sc2dh::preview::MapPreviewDataReader reader;
    const auto descriptor = reader.parseTerrainXml(QByteArrayLiteral(
        "<terrain><heightMap dim=\"3 2\" offset=\"10 20 0\" scale=\"2 4 1\">"
        "<vertData quantizeBias=\"-1\" quantizeScale=\"0.25\"/>"
        "</heightMap></terrain>"));
    QVERIFY2(descriptor.complete, qPrintable(descriptor.errors.join(QStringLiteral("; "))));
    QCOMPARE(descriptor.gridWidth, 3);
    QCOMPARE(descriptor.gridHeight, 2);
    QCOMPARE(descriptor.worldBounds.xMin, 10.0);
    QCOMPARE(descriptor.worldBounds.yMin, 20.0);
    QCOMPARE(descriptor.worldBounds.xMax, 14.0);
    QCOMPARE(descriptor.worldBounds.yMax, 24.0);

    const auto appendU32 = [](QByteArray *bytes, quint32 value) {
        const quint32 little = qToLittleEndian(value);
        bytes->append(reinterpret_cast<const char *>(&little), sizeof(little));
    };
    const auto appendU16 = [](QByteArray *bytes, quint16 value) {
        const quint16 little = qToLittleEndian(value);
        bytes->append(reinterpret_cast<const char *>(&little), sizeof(little));
    };
    QByteArray heightMap;
    appendU32(&heightMap, 0x50414D48u); // HMAP
    appendU32(&heightMap, 101u);
    appendU32(&heightMap, 3u);
    appendU32(&heightMap, 2u);
    heightMap.append(16, '\0');
    for (quint16 value = 0; value < 6; ++value) {
        appendU16(&heightMap, quint16(100 + value));
        appendU16(&heightMap, quint16(10 + value));
        appendU16(&heightMap, value == 2 ? quint16(0x9000) : quint16(0));
    }
    QStringList warnings;
    const QImage rendered = reader.renderHeightMap(heightMap, descriptor, &warnings);
    QVERIFY2(!rendered.isNull(), qPrintable(warnings.join(QStringLiteral("; "))));
    QCOMPARE(rendered.size(), QSize(3, 2));

    const QByteArray truncated = heightMap.left(heightMap.size() - 1);
    warnings.clear();
    QVERIFY(reader.renderHeightMap(truncated, descriptor, &warnings).isNull());
    QVERIFY(!warnings.isEmpty());

    QByteArray mapInfo;
    appendU32(&mapInfo, 0x4D617049u); // IpaM
    appendU32(&mapInfo, 27u);
    appendU32(&mapInfo, 192u);
    appendU32(&mapInfo, 128u);
    const auto approximateBounds = reader.parseMapInfoDimensions(mapInfo, &warnings);
    QVERIFY(approximateBounds.valid);
    QCOMPARE(approximateBounds.xMax, 192.0);
    QCOMPARE(approximateBounds.yMax, 128.0);
}

void CoreTests::maximumCompressionFailurePathsPreserveSourceAndOutput()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive writer is unavailable.");
#else
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString sourcePath = QDir(dir.path()).absoluteFilePath(QStringLiteral("CompressionSource.SC2Map"));
    QString error;
    QVERIFY2(createTestMpqArchive(sourcePath,
                                  {{QStringLiteral("MapScript.galaxy"), QByteArrayLiteral("void InitMap() {}\n")},
                                   {QStringLiteral("Objects"), QByteArray(8192, 'A')}},
                                  &error),
             qPrintable(error));
    QFile sourceFile(sourcePath);
    QVERIFY(sourceFile.open(QIODevice::ReadOnly));
    const QByteArray originalBytes = sourceFile.readAll();
    sourceFile.close();

    sc2dh::compression::ArchiveCompressionService service;
    const QString existingOutput = QDir(dir.path()).absoluteFilePath(QStringLiteral("Existing.SC2Map"));
    QVERIFY(writeTextFile(existingOutput, QByteArrayLiteral("do not replace")));
    sc2dh::compression::ArchiveCompressionRequest existingRequest{sourcePath, existingOutput};
    const auto existingResult = service.compressCompatibleCopy(existingRequest);
    QVERIFY(!existingResult.success);
    QFile existingFile(existingOutput);
    QVERIFY(existingFile.open(QIODevice::ReadOnly));
    QCOMPARE(existingFile.readAll(), QByteArrayLiteral("do not replace"));

    const QString noSpaceOutput = QDir(dir.path()).absoluteFilePath(QStringLiteral("NoSpace.SC2Map"));
    sc2dh::compression::ArchiveCompressionRequest noSpaceRequest{sourcePath, noSpaceOutput};
    noSpaceRequest.availableBytesOverride = 0;
    const auto noSpaceResult = service.compressCompatibleCopy(noSpaceRequest);
    QCOMPARE(noSpaceResult.status, QStringLiteral("BLOCKED_INSUFFICIENT_SPACE"));
    QVERIFY(!QFileInfo::exists(noSpaceOutput));

    const QString cancelledOutput = QDir(dir.path()).absoluteFilePath(QStringLiteral("Cancelled.SC2Map"));
    sc2dh::compression::ArchiveCompressionRequest cancelledRequest{sourcePath, cancelledOutput};
    cancelledRequest.availableBytesOverride = std::numeric_limits<qint64>::max();
    cancelledRequest.isCancelled = [] { return true; };
    const auto cancelledResult = service.compressCompatibleCopy(cancelledRequest);
    QCOMPARE(cancelledResult.status, QStringLiteral("CANCELLED"));
    QVERIFY(!QFileInfo::exists(cancelledOutput));

    const QString verifyCancelledOutput = QDir(dir.path()).absoluteFilePath(QStringLiteral("VerifyCancelled.SC2Map"));
    int cancellationChecks = 0;
    sc2dh::compression::ArchiveCompressionRequest verifyCancelledRequest{sourcePath, verifyCancelledOutput};
    verifyCancelledRequest.availableBytesOverride = std::numeric_limits<qint64>::max();
    verifyCancelledRequest.isCancelled = [&cancellationChecks] { return ++cancellationChecks >= 3; };
    const auto verifyCancelledResult = service.compressCompatibleCopy(verifyCancelledRequest);
    QVERIFY2(verifyCancelledResult.status == QStringLiteral("CANCELLED"),
             qPrintable(verifyCancelledResult.status + QStringLiteral(": ") + verifyCancelledResult.error));
    QVERIFY(!QFileInfo::exists(verifyCancelledOutput));

    const QString corruptPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Corrupt.SC2Map"));
    QVERIFY(writeTextFile(corruptPath, QByteArrayLiteral("not an MPQ archive")));
    const QString corruptOutput = QDir(dir.path()).absoluteFilePath(QStringLiteral("CorruptOutput.SC2Map"));
    sc2dh::compression::ArchiveCompressionRequest corruptRequest{corruptPath, corruptOutput};
    corruptRequest.availableBytesOverride = std::numeric_limits<qint64>::max();
    const auto corruptResult = service.compressCompatibleCopy(corruptRequest);
    QVERIFY(!corruptResult.success);
    QVERIFY(!QFileInfo::exists(corruptOutput));

    const QString compactedOutput = QDir(dir.path()).absoluteFilePath(QStringLiteral("Compacted.SC2Map"));
    sc2dh::compression::ArchiveCompressionRequest compactRequest{sourcePath, compactedOutput};
    compactRequest.availableBytesOverride = std::numeric_limits<qint64>::max();
    const auto compactResult = service.compressCompatibleCopy(compactRequest);
    QVERIFY2(compactResult.success, qPrintable(compactResult.error));
    QVERIFY(compactResult.sourceUnchanged);
    QVERIFY(compactResult.logicalEntryEquality);
    QVERIFY(compactResult.structuralVerification);
    if (QFileInfo::exists(compactedOutput))
        QVERIFY(QFileInfo(compactedOutput).size() < QFileInfo(sourcePath).size());
    else
        QCOMPARE(compactResult.status, QStringLiteral("NO_COMPATIBLE_SIZE_GAIN"));

    QFile sourceAfter(sourcePath);
    QVERIFY(sourceAfter.open(QIODevice::ReadOnly));
    QCOMPARE(sourceAfter.readAll(), originalBytes);
    const QStringList remainingFiles = QDir(dir.path()).entryList(QDir::Files);
    for (const QString &name : remainingFiles) {
        QVERIFY2(!name.contains(QStringLiteral(".compress-stage-"))
                     && !name.contains(QStringLiteral(".sc2dh-stage-"))
                     && !name.endsWith(QStringLiteral(".compact")),
                 qPrintable(QStringLiteral("Temporary archive helper was not cleaned: %1").arg(name)));
    }
#endif
}

void CoreTests::decorationXmlRoundTripAndRegionScopeIsolation()
{
    const QByteArray objects = QByteArrayLiteral(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
        "<PlacedObjects Version=\"27\">\r\n"
        "    <ObjectDoodad Id=\"100\" Variation=\"0\" Position=\"10,10,8\" Rotation=\"1.570796\" Pitch=\"0.25\" Roll=\"-0.5\" Scale=\"1,2,3\" TintColor=\"255,128,0 1.5\" TeamColor=\"0\" Type=\"TreeVisual\"><Flag Index=\"HeightAbsolute\" Value=\"1\"/></ObjectDoodad>\r\n"
        "    <ObjectDoodad Id=\"200\" Position=\"100,100,0\" Rotation=\"0\" Scale=\"1,1,1\" Type=\"RockVisual\"/>\r\n"
        "    <ObjectDoodad Id=\"300\" Position=\"15,10,0\" Rotation=\"0\" Scale=\"1,1,1\" Type=\"EdgeVisual\"/>\r\n"
        "</PlacedObjects>\r\n");
    const QByteArray outsideRaw = QByteArrayLiteral(
        "<ObjectDoodad Id=\"200\" Position=\"100,100,0\" Rotation=\"0\" Scale=\"1,1,1\" Type=\"RockVisual\"/>");

    sc2dh::decor::DecorationStreamingPlanner planner;
    const QVector<sc2dh::decor::DoodadPlacement> parsed = planner.parseObjects(objects);
    QCOMPARE(parsed.size(), 3);
    QCOMPARE(parsed.front().pitch, 0.25);
    QCOMPARE(parsed.front().roll, -0.5);
    QCOMPARE(parsed.front().z, 8.0);
    QCOMPARE(parsed.front().placementFlags.value(QStringLiteral("HeightAbsolute")), QStringLiteral("1"));
    QVERIFY(parsed.front().dynamicCandidate);
    QString roundTripError;
    QVERIFY2(planner.verifyPlacementRoundTrip(parsed.front(), &roundTripError), qPrintable(roundTripError));

    sc2dh::decor::DecorZone zone;
    zone.id = 1;
    zone.name = QStringLiteral("Real Region");
    zone.xMin = 5.0;
    zone.yMin = 5.0;
    zone.xMax = 15.0;
    zone.yMax = 15.0;
    zone.geometry.kind = sc2dh::region::RegionShapeKind::Circle;
    zone.geometry.center = {10.0, 10.0};
    zone.geometry.radius = 5.0;
    zone.geometry.bounds = {5.0, 5.0, 15.0, 15.0, true};
    zone.geometry.supported = true;

    const sc2dh::decor::DecorationOptimizedArtifacts artifacts =
        planner.createOptimizedArtifacts(objects, {zone});
    QVERIFY2(artifacts.valid, qPrintable(artifacts.warnings.join(QStringLiteral("; "))));
    QVERIFY(artifacts.roundTripVerified);
    QVERIFY(artifacts.outsideScopePreserved);
    QCOMPARE(artifacts.removedDoodadIndices, QVector<int>{0});
    QVERIFY(!artifacts.optimizedObjectsBytes.contains("Id=\"100\""));
    QVERIFY(artifacts.optimizedObjectsBytes.contains(outsideRaw));
    QVERIFY(artifacts.optimizedObjectsBytes.contains("Id=\"300\""));
    QCOMPARE(artifacts.plan.boundaryDoodads, QVector<int>{2});
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral(
        "DecorOpt_CreateActor(1, \"TreeVisual\", 1.0, 2.0, 3.0, 0, 0, \"10.0,10.0,8.0 ")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("DecorOpt_SetTransform(a, transform)")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("libNtve_gf_SetScaleAbsolute(scaleX, scaleY, scaleZ, 0.0)")));
    QVERIFY(!artifacts.galaxySource.contains(QStringLiteral("libNtve_gf_SetScale(scaleX, scaleY, scaleZ, 0.0)")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("DecorOpt_SetTransform(placement, transform)")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("libNtve_gf_SetTintColor(Color(100.0, 50.196078, 0.0), 1.5, 0.0)")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("ActorSend(a, \"SetVisibility 1\")")));
}

void CoreTests::decorationStreamingParsesZonesAndGeneratesGalaxy()
{
    const QByteArray objects = QByteArrayLiteral(
        "ObjectDoodad { Id = 1 Name = \"CrateA\" Type = \"CrateDoodad\" Position = (10, 20, 0) Rotation = 1.5707963267948966 Pitch = 0.17453292519943295 Roll = -0.3490658503988659 Scale = 1.25 }\n"
        "ObjectDoodad { Id = 2 Name = \"CrateB\" Type = \"CrateDoodad\" Position = (110, 20, 0) Scale = (1, 2, 1) }\n"
        "ObjectDoodad { Id = 3 Name = \"PathBlock\" Type = \"PathingBlocker\" Position = (15, 25, 0) Flags = \"Pathing\" }\n"
        "ObjectDoodad { Id = 4 Name = \"Raised\" Type = \"RaisedVisual\" Position = (20, 25, 2) }\n");

    sc2dh::decor::DecorationStreamingPlanner planner;
    const QVector<sc2dh::decor::DecorZone> zones = {
        {1, QStringLiteral("Left"), 0.0, 0.0, 50.0, 50.0},
        {2, QStringLiteral("Right"), 100.0, 0.0, 150.0, 50.0}
    };
    QStringList warnings;
    const sc2dh::decor::DecorationStreamingPlan plan = planner.buildPlan(objects, zones, &warnings);
    QVERIFY(warnings.isEmpty());
    QCOMPARE(plan.doodads.size(), 4);
    QCOMPARE(plan.zones.size(), 2);
    QCOMPARE(plan.zones.at(0).doodadIndices.size(), 2);
    QCOMPARE(plan.zones.at(1).doodadIndices.size(), 1);
    QCOMPARE(plan.staticOnlyDoodads.size(), 1);
    QVERIFY(std::any_of(plan.staticOnlyDoodads.cbegin(), plan.staticOnlyDoodads.cend(), [&plan](int index) {
        return plan.doodads.at(index).staticOnlyReason.contains(QStringLiteral("footprint"));
    }));

    sc2dh::decor::GalaxyGenerationOptions options;
    options.functionPrefix = QStringLiteral("NAME_OUT_FUNK");
    options.batchLimit = 8;
    const QString galaxy = planner.generateGalaxy(plan, options);
    QVERIFY(galaxy.contains(QStringLiteral("void DecorOpt_Init()")));
    QVERIFY(galaxy.contains(QStringLiteral("void DecorOpt_CreateZone(int zoneId)")));
    QVERIFY(galaxy.contains(QStringLiteral("void DecorOpt_ClearZone(int zoneId)")));
    QVERIFY(galaxy.contains(QStringLiteral("bool DecorOpt_IsZoneLoaded(int zoneId)")));
    QVERIFY(galaxy.contains(QStringLiteral("void Create_NAME_OUT_FUNK_1()")));
    QVERIFY(galaxy.contains(QStringLiteral("void Create_NAME_OUT_FUNK_2()")));
    QVERIFY(galaxy.contains(QStringLiteral("if (DecorOpt_Loaded[1]) { DecorOpt_ShowZone(1); return; }")));
    QVERIFY(galaxy.contains(QStringLiteral("a = ActorCreate(scope, actorType, null, null, null);")));
    const qsizetype catalogOffset = galaxy.indexOf(QStringLiteral(
        "modelLink = CatalogFieldValueGet(c_gameCatalogActor, actorType, \"Model\", 0);"));
    const qsizetype createOffset = galaxy.indexOf(QStringLiteral(
        "a = ActorCreate(scope, actorType, modelLink, IntToString(variation), null);"));
    QVERIFY(catalogOffset >= 0 && createOffset > catalogOffset);
    QVERIFY(!galaxy.contains(QStringLiteral("a = libNtve_gf_ActorLastCreated();")));
    QVERIFY(!galaxy.contains(QStringLiteral("libNtve_gf_CreateActorAtPoint")));
    QVERIFY(galaxy.contains(QStringLiteral(
        "DecorOpt_CreateActor(1, \"CrateDoodad\", 1.25, 1.25, 1.25, 0, -1, \"10.0,20.0,0.0 ")));
    const auto orientation = QRegularExpression(QStringLiteral(R"re("10.0,20.0,0.0 ([^ ]+) ([^ ]+) )re")).match(galaxy);
    QVERIFY(orientation.hasMatch());
    const auto components = (orientation.captured(1) + QLatin1Char(',') + orientation.captured(2)).split(QLatin1Char(','));
    const double ten = 10.0 * 3.14159265358979323846 / 180.0;
    const double twenty = 20.0 * 3.14159265358979323846 / 180.0;
    const QVector<double> expectedBasis{std::cos(ten), 0.0, -std::sin(ten),
                                      std::sin(ten)*std::cos(twenty), -std::sin(twenty), std::cos(ten)*std::cos(twenty)};
    QCOMPARE(components.size(),expectedBasis.size());
    for (int i = 0; i < components.size(); ++i)
        QVERIFY(std::abs(components[i].toDouble() - expectedBasis[i]) < 2e-14);
    QVERIFY(galaxy.contains(QStringLiteral("0.0,-1.0,0.0 0.0,0.0,1.0")));
    QVERIFY(!galaxy.contains(QStringLiteral("SetRotationYPR")));
    QVERIFY(galaxy.contains(QStringLiteral("if (modelLink != \"\" && variation >= 0)")));
    QVERIFY(!galaxy.contains(QStringLiteral("\"EditorAnim\"")));
    QVERIFY(galaxy.contains(QStringLiteral("ActorSend(a, libNtve_gf_ModelSwap(modelLink, variation));")));
    QVERIFY(!galaxy.contains(QStringLiteral("AnimPlay ")));
    QVERIFY(!galaxy.contains(QStringLiteral("AnimBracketStart ")));
    QVERIFY(galaxy.contains(QStringLiteral(
        "20.0,25.0,2.0 ")));
    QVERIFY(galaxy.contains(QStringLiteral("void Create_NAME_OUT_FUNK_1()")));
    QVERIFY(galaxy.contains(QStringLiteral("void Clear_NAME_OUT_FUNK_1()")));
    QVERIFY(galaxy.contains(QStringLiteral("void Create_NAME_OUT_FUNK_All()")));
    QStringList galaxyErrors;
    QVERIFY2(planner.validateGeneratedGalaxy(galaxy, &galaxyErrors), qPrintable(galaxyErrors.join(QStringLiteral("; "))));
    QVERIFY(!galaxy.contains(QStringLiteral("PathingBlocker")));
    QVERIFY(galaxy.contains(QStringLiteral("RaisedVisual")));
    QVERIFY(galaxy.contains(QStringLiteral("void DecorOpt_ShowRegion(region target)")));
}

void CoreTests::decorationStreamingInitializesPlacementBeforeDoodad()
{
    sc2dh::decor::DecorationStreamingPlanner planner;
    const auto plan = planner.buildPlan(QByteArrayLiteral(
        "<PlacedObjects><ObjectDoodad Id=\"1\" Type=\"CustomWindSock\" Position=\"38,48,0.11\" Variation=\"1\"/>"
        "<ObjectDoodad Id=\"2\" Type=\"CustomSnow\" Position=\"44,50,0\"/>"
        "<ObjectDoodad Id=\"1462860423\" Type=\"Aiur_Temple_Bigwalls\" Position=\"114.5,224.5,-11.4011\" Variation=\"6\" Rotation=\"6.2541\" Pitch=\"5.672\" Scale=\"5,5,5\">"
        "<Flag Index=\"HeightOffset\" Value=\"1\"/><Flag Index=\"HeightAbsolute\" Value=\"1\"/><Flag Index=\"ForcePlacement\" Value=\"1\"/></ObjectDoodad>"
        "<ObjectDoodad Id=\"976817021\" Type=\"Aiur_City_Platform\" Position=\"106.2568,216.7817,-20.0234\" Variation=\"1\" Rotation=\"0.9812\" Scale=\"1.5,1.5,1.5\"/>"
        "<ObjectDoodad Id=\"3\" Type=\"Outside\" Position=\"500,500,0\"/></PlacedObjects>"),
        {{1, QStringLiteral("Area"), 1.0, 1.0, 300.0, 300.0}});
    const QByteArray original = QByteArrayLiteral(
        "<?xml version=\"1.0\"?><Catalog><!-- Custom behavior must survive. -->"
        "<CActorDoodad id=\"CustomWindSock\" parent=\"WindSockBase\"><On Terms=\"ActorCreation\" Send=\"AnimPlay Work Stand,Work PlayForever\"/>"
        "<HostSiteOps Ops=\"SOpHeight SOpTilt\" HoldPosition=\"0\" HoldRotation=\"0\"/>"
        "<FogVisibility value=\"Snapshot\"/></CActorDoodad></Catalog>");
    QByteArray catalog;
    QString error;
    QVERIFY2(planner.generateRuntimeActorCatalog(plan, original, &catalog, &error), qPrintable(error));
    pugi::xml_document document;
    QVERIFY(document.load_buffer(catalog.constData(), size_t(catalog.size()), pugi::parse_full));
    const auto root = document.child("Catalog");
    const auto originalActor = root.find_child_by_attribute("id", "CustomWindSock");
    QCOMPARE(QString::fromUtf8(originalActor.child("On").attribute("Send").value()), QStringLiteral("AnimPlay Work Stand,Work PlayForever"));
    QCOMPARE(QString::fromUtf8(originalActor.child("FogVisibility").attribute("value").value()), QStringLiteral("Snapshot"));
    // The bypass is instance-local: native placements of this same catalog
    // type must retain their original host operations and behavior.
    QCOMPARE(QString::fromUtf8(originalActor.child("HostSiteOps").attribute("Ops").value()), QStringLiteral("SOpHeight SOpTilt"));
    QCOMPARE(QString::fromUtf8(originalActor.child("HostSiteOps").attribute("HoldPosition").value()), QStringLiteral("0"));
    QCOMPARE(QString::fromUtf8(originalActor.child("HostSiteOps").attribute("HoldRotation").value()), QStringLiteral("0"));
    for (const auto &type : {QStringLiteral("CustomWindSock"), QStringLiteral("CustomSnow")}) {
        const auto profile = root.find_child_by_attribute("id", type.toUtf8().constData());
        QCOMPARE(QString::fromUtf8(profile.name()), QStringLiteral("CActorDoodad"));
        QCOMPARE(QString::fromUtf8(profile.child("CopySource").attribute("value").value()), QStringLiteral("SC2DH_DecorPlacementSource"));
        if (type == QStringLiteral("CustomWindSock")) {
            QCOMPARE(QString::fromUtf8(profile.attribute("parent").value()), QStringLiteral("WindSockBase"));
        } else {
            QVERIFY(!profile.attribute("parent"));
            QVERIFY(!profile.child("On"));
            QVERIFY(!profile.child("FogVisibility"));
        }
        QCOMPARE(QString::fromUtf8(profile.find_child_by_attribute("AcceptedTransfers", "index", "Position").attribute("value").value()), QStringLiteral("1"));
        QCOMPARE(QString::fromUtf8(profile.find_child_by_attribute("AcceptedTransfers", "index", "Rotation").attribute("value").value()), QStringLiteral("1"));
        QVERIFY(!profile.child("DoodadFlags"));
    }
    QVERIFY(!root.find_child_by_attribute("id", "Outside"));
    const QString galaxy = planner.generateGalaxy(plan);
    QVERIFY(!galaxy.contains(QStringLiteral("SetBearings")));
    QVERIFY(galaxy.contains(QStringLiteral("libNtve_gf_ActorMsg1(\"SetPosition\", StringWord(transform, 1))")));
    QVERIFY(galaxy.contains(QStringLiteral("libNtve_gf_ActorMsg1(\"SetRotation\", StringWord(transform, 2) + \" \" + StringWord(transform, 3))")));
    const auto position = galaxy.indexOf(QStringLiteral("DecorOpt_SetTransform(placement, transform);"));
    const auto creation = galaxy.indexOf(QStringLiteral("a = ActorCreate(scope, actorType, modelLink, IntToString(variation), null);"));
    const auto placementBypass = galaxy.indexOf(QStringLiteral("ActorSend(a, libNtve_gf_HostSiteOpsSet(\"::Host\", \"\", 1, 1));"));
    const auto modelPosition = galaxy.indexOf(QStringLiteral("DecorOpt_SetTransform(a, transform);"));
    const auto modelScale = galaxy.indexOf(QStringLiteral("ActorSend(a, libNtve_gf_SetScaleAbsolute"));
    QVERIFY(position >= 0 && creation > position);
    QVERIFY(!galaxy.contains(QStringLiteral("PreloadModel(modelPath")));
    // Initial CopySource placement protects construction/fog bounds. Explicit
    // placement afterwards pins CActorDoodad's world position instead of
    // falling back to the unplaced script scope plus its height offset.
    QVERIFY(modelPosition > creation && modelScale > modelPosition);
    QVERIFY(modelPosition > galaxy.indexOf(QStringLiteral("if (a == null)")));
    QVERIFY(placementBypass > galaxy.indexOf(QStringLiteral("if (a == null)")));
    QVERIFY(modelPosition > placementBypass);
    QCOMPARE(galaxy.count(QStringLiteral("libNtve_gf_HostSiteOpsSet(")), 1);
    // Actual KSP-3 placements: retain the large wall's variant/scale and the
    // adjacent platform's below-surface world Z, independently of rotation.
    QVERIFY(galaxy.contains(QStringLiteral("DecorOpt_CreateActor(1, \"Aiur_Temple_Bigwalls\", 5.0, 5.0, 5.0, 6, -1, \"114.5,224.5,-11.4011 ")));
    QVERIFY(galaxy.contains(QStringLiteral("DecorOpt_CreateActor(1, \"Aiur_City_Platform\", 1.5, 1.5, 1.5, 1, -1, \"106.2568,216.7817,-20.0234 ")));
    QVERIFY(galaxy.contains(QStringLiteral("ActorScopeKill(DecorOpt_Scopes[DecorOpt_ActorOffset(zoneId) + i])")));
    QVERIFY(!galaxy.contains(QStringLiteral("    // SC2DH identity ")));
    QVERIFY(!planner.generateRuntimeActorCatalog(plan, catalog, &catalog, &error));
    QVERIFY(error.contains(QStringLiteral("reserved")));
    QVERIFY(!planner.generateRuntimeActorCatalog(plan, QByteArrayLiteral("<Broken>"), &catalog, &error));
}

void CoreTests::decorationStreamingRestoresExecutableGalaxy()
{
    using namespace sc2dh::decor;
    const QByteArray original = QByteArrayLiteral(
        "<PlacedObjects><ObjectDoodad Id=\"1462860423\" Type=\"Aiur_Temple_Bigwalls\" Position=\"114.5,224.5,-11.4011\" Rotation=\"6.2541\" Pitch=\"5.672\" Roll=\"0.47\" Scale=\"5,4,3\" Variation=\"6\">"
        "<Flag Index=\"HeightAbsolute\" Value=\"1\"/></ObjectDoodad>"
        "<ObjectDoodad Id=\"976817021\" Type=\"Aiur_City_Platform\" Position=\"106.2568,216.7817,-20.0234\" Rotation=\"0.9812\"/>"
        "<ObjectDoodad Id=\"4\" Type=\"Rain\" Position=\"100,220,0\" TintColor=\"NULL 0.3\"/>"
        "<ObjectDoodad Id=\"5\" Type=\"Tree\" Position=\"100,220,0\" TintColor=\"51,102,153 1.2\" TeamColor=\"2\"/>"
        "<ObjectDoodad Id=\"21\" Type=\"TerrainObjectRoad\" Position=\"110,220,0\"/>"
        "<ObjectUnit Id=\"9\" UnitType=\"Marine\" Player=\"2\" Position=\"100,220,0\" Rotation=\"0.4\"><Flag Index=\"ForcePlacement\" Value=\"1\"/></ObjectUnit>"
        "</PlacedObjects>");
    DecorationStreamingPlanner planner;
    const QVector<DecorZone> zones{{8,QStringLiteral("Map_3"),0,0,256,256}};
    const auto artifacts = planner.createOptimizedArtifacts(original,zones);
    QVERIFY(artifacts.valid);
    QByteArray restored;
    QString error;
    int doodads=0, units=0;
    QVERIFY2(planner.restoreObjectsFromGalaxy(artifacts.optimizedObjectsBytes,artifacts.galaxySource,
                                             &restored,&doodads,&units,&error),qPrintable(error));
    QCOMPARE(doodads,4); QCOMPARE(units,1);
    // Older converted maps used a single, rejected SetBearings message.
    // Their script geometry must remain importable after the runtime fix.
    QString legacy = artifacts.galaxySource;
    const QRegularExpression placementLiteral(QStringLiteral(R"re((a = DecorOpt_CreateActor\([^\n]+, )"([^"{}']+)"\);)re"));
    legacy.replace(placementLiteral, QStringLiteral("\\1\"SetBearings {'\\2'}\");"));
    QByteArray legacyRestored;
    QVERIFY2(planner.restoreObjectsFromGalaxy(artifacts.optimizedObjectsBytes,legacy,
                                             &legacyRestored,&doodads,&units,&error),qPrintable(error));
    QCOMPARE(legacyRestored, restored);
    const auto expected = planner.parseObjects(original);
    const auto actual = planner.parseObjects(restored);
    QCOMPARE(actual.size(),expected.size());
    for (const auto &e : expected) {
        const auto it = std::find_if(actual.cbegin(),actual.cend(),[&](const auto &a){return a.id==e.id;});
        QVERIFY(it!=actual.cend());
        QCOMPARE(it->type,e.type); QCOMPARE(it->x,e.x); QCOMPARE(it->y,e.y); QCOMPARE(it->z,e.z);
        QCOMPARE(it->scaleX,e.scaleX); QCOMPARE(it->scaleY,e.scaleY); QCOMPARE(it->scaleZ,e.scaleZ);
        QCOMPARE(it->placementFlags,e.placementFlags);
        QCOMPARE(it->variation.toInt(),e.variation.toInt());
        QCOMPARE(it->teamColor,e.teamColor);
        QCOMPARE(it->tintColor,e.tintColor);
        // Compare an independently composed quaternion, allowing equivalent Euler decompositions.
        auto q = [](const DoodadPlacement &p) {
            const double a=p.rotation/2,b=p.pitch/2,c=p.roll/2;
            return QVector<double>{std::cos(a)*std::sin(b)*std::cos(c)-std::sin(a)*std::cos(b)*std::sin(c),
                std::cos(a)*std::cos(b)*std::sin(c)+std::sin(a)*std::sin(b)*std::cos(c),
                std::sin(a)*std::cos(b)*std::cos(c)+std::cos(a)*std::sin(b)*std::sin(c),
                std::cos(a)*std::cos(b)*std::cos(c)-std::sin(a)*std::sin(b)*std::sin(c)};
        };
        const auto eq=q(e), aq=q(*it);
        double dot=0; for(int i=0;i<4;++i) dot+=eq[i]*aq[i];
        QVERIFY2(std::abs(std::abs(dot)-1.0)<1e-10,qPrintable(e.id));
    }
    QVERIFY(restored.contains("TerrainObjectRoad"));
    QCOMPARE(planner.parseUnits(restored).front().forcePlacement,true);
    // Change the executable final position; identity annotations cannot supply it.
    QString edited = artifacts.galaxySource;
    QVERIFY(edited.contains(QStringLiteral("114.5,224.5,-11.4011")));
    edited.replace(QStringLiteral("114.5,224.5,-11.4011"),QStringLiteral("113.0,223.0,-30.0"));
    QVERIFY2(planner.restoreObjectsFromGalaxy(artifacts.optimizedObjectsBytes,edited,&restored,&doodads,&units,&error),qPrintable(error));
    const auto changed=planner.parseObjects(restored);
    const auto wall=std::find_if(changed.cbegin(),changed.cend(),[](const auto &x){return x.id==QStringLiteral("1462860423");});
    QCOMPARE(wall->x,113.0); QCOMPARE(wall->y,223.0); QCOMPARE(wall->z,-30.0);
    const QByteArray sentinel("unchanged"); restored=sentinel;
    QVERIFY(!planner.restoreObjectsFromGalaxy(original,edited,&restored,&doodads,&units,&error));
    QCOMPARE(restored,sentinel);
    QString invalid=edited;
    invalid.replace(QStringLiteral("    actor a;"),QStringLiteral("    actor a;\n    ActorSend(a, \"SetPositionH 0,0,0\");"));
    QVERIFY(!planner.restoreObjectsFromGalaxy(artifacts.optimizedObjectsBytes,invalid,&restored,&doodads,&units,&error));
    QCOMPARE(restored,sentinel);
    QString truncated = edited;
    truncated.remove(QRegularExpression(QStringLiteral("    a = DecorOpt_CreateActor[^\\n]+\\n")));
    QVERIFY(!planner.restoreObjectsFromGalaxy(artifacts.optimizedObjectsBytes,truncated,&restored,&doodads,&units,&error));
    QCOMPARE(restored,sentinel);
    const auto staticScript=planner.staticPlacementGalaxy(edited);
    QVERIFY(staticScript.contains(QStringLiteral("void Create_Game_area_8()")));
    QVERIFY(!staticScript.contains(QStringLiteral("ActorCreate(")));
    QVERIFY(!staticScript.contains(QStringLiteral("DecorOpt_CreatePart_")));
#ifdef SC2DH_USE_STORMLIB
    QTemporaryDir dir;
    const QString source=QDir(dir.path()).filePath(QStringLiteral("NoJson.SC2Map"));
    QVERIFY2(createTestMpqArchive(source,{
        {QStringLiteral("Objects"),artifacts.optimizedObjectsBytes},
        {QStringLiteral("scripts/sc2dh_decor_opt.galaxy"),edited.toUtf8()},
        {QStringLiteral("MapScript.galaxy"),QByteArrayLiteral("include \"scripts/sc2dh_decor_opt.galaxy\"\nvoid InitMap() { Create_Game_area_8(); }\n")},
        {QStringLiteral("ComponentList.SC2Components"),QByteArrayLiteral("<Components><DataComponent Type=\"gada\"/></Components>")}
    },&error),qPrintable(error));
    const QString output=QDir(dir.path()).filePath(QStringLiteral("Imported.SC2Map"));
    const auto result=DecorationMapCopyService().restoreGalaxyCopy({source,output});
    QVERIFY2(result.success,qPrintable(result.error));
    QVERIFY(result.sourceUnchanged); QCOMPARE(result.restoredDoodads,4); QCOMPARE(result.restoredUnits,1);
    Sc2Archive archive; QVERIFY(archive.load(output,&error)); QByteArray objects, runtime;
    QVERIFY(archive.readEntry(QStringLiteral("Objects"),&objects,&error));
    QVERIFY(objects.contains("113,223,-30"));
    QVERIFY(archive.readEntry(QStringLiteral("scripts/sc2dh_decor_opt.galaxy"),&runtime,&error));
    QVERIFY(!runtime.contains("ActorCreate("));
    QVERIFY(!archive.allEntries().contains(QStringLiteral("sc2dh/decor_restore_v1.json")));
#endif
}

void CoreTests::decorationStreamingRegionEntryRestoresVisibility()
{
    using namespace sc2dh::decor;
    const QByteArray objects = QByteArrayLiteral(
        "<PlacedObjects><ObjectDoodad Id=\"1\" Type=\"Tree\" Position=\"10,10,0\"/>"
        "<ObjectDoodad Id=\"2\" Type=\"Tree\" Position=\"150,10,-5\"/>"
        "<ObjectDoodad Id=\"3\" Type=\"Wall\" Position=\"250,10,-10\"/></PlacedObjects>");
    const QVector<DecorZone> zones{{35, QStringLiteral("Map_1_Doodads"),0,0,100,100},
                                 {36, QStringLiteral("Map_2_Doodads"),0,0,200,100},
                                 {8, QStringLiteral("Map_3"),0,0,300,100}};
    GalaxyGenerationOptions options;
    options.useRegionNames = true;
    options.entireMapEntryZoneId = 8;
    DecorationStreamingPlanner planner;
    const auto plan = planner.buildPlan(objects, zones);
    const auto galaxy = planner.generateGalaxy(plan, options);
    QVERIFY(galaxy.contains(QStringLiteral("actor[4] DecorOpt_Actors;")));
    QVERIFY(galaxy.contains(QStringLiteral("point[4] DecorOpt_Positions;")));
    QVERIFY(galaxy.contains(QStringLiteral("if (DecorOpt_Loaded[35]) { DecorOpt_ShowZone(35); return; }")));
    const auto entry = [&](const QString &name) {
        const qsizetype begin = galaxy.indexOf(QStringLiteral("void Create_%1() {").arg(name));
        return galaxy.mid(begin, galaxy.indexOf(QStringLiteral("\n}"), begin)-begin);
    };
    const auto first = entry(QStringLiteral("Map_1_Doodads"));
    QVERIFY(first.contains(QStringLiteral("DecorOpt_Load_Map_1_Doodads();")));
    QVERIFY(!first.contains(QStringLiteral("DecorOpt_Load_Map_2_Doodads();")));
    QVERIFY(!first.contains(QStringLiteral("DecorOpt_Load_Map_3();")));
    QVERIFY(!first.contains(QStringLiteral("DecorOpt_ClearZone(")));
    const auto second = entry(QStringLiteral("Map_2_Doodads"));
    QVERIFY(second.contains(QStringLiteral("DecorOpt_Load_Map_1_Doodads();")));
    QVERIFY(second.contains(QStringLiteral("DecorOpt_Load_Map_2_Doodads();")));
    QVERIFY(!second.contains(QStringLiteral("DecorOpt_Load_Map_3();")));
    QVERIFY(!second.contains(QStringLiteral("DecorOpt_ClearZone(")));
    QVERIFY(second.contains(QStringLiteral("DecorOpt_ShowRegion(RegionFromId(36));")));
    QVERIFY(galaxy.contains(QStringLiteral("RegionContainsPoint(target, DecorOpt_Positions[slot])")));
    QVERIFY(galaxy.contains(QStringLiteral("void Create_Entire_Map() { DecorOpt_CreateAll(); DecorOpt_ShowRegion(null); DecorOpt_ShowAllUnits(); }")));
    QVERIFY(entry(QStringLiteral("Map_3")).contains(QStringLiteral("Create_Entire_Map();")));
    GalaxyGenerationOptions namedEntries = options;
    namedEntries.publicFunctionNames = {{35, QStringLiteral("Map_1")}, {36, QStringLiteral("Map_2")}, {8, QStringLiteral("Map_3")}};
    const QString namedGalaxy = planner.generateGalaxy(plan, namedEntries);
    QVERIFY(namedGalaxy.contains(QStringLiteral("void Create_Map_1()")));
    QVERIFY(namedGalaxy.contains(QStringLiteral("void Create_Map_2()")));
    QVERIFY(namedGalaxy.contains(QStringLiteral("void Create_Map_1_Doodads() { Create_Map_1(); }")));
    QVERIFY(namedGalaxy.contains(QStringLiteral("void Create_Map_2_Doodads() { Create_Map_2(); }")));
    QVERIFY(namedGalaxy.contains(QStringLiteral("UnitCreate(1, unitType, createFlags | c_unitCreateIgnorePlacement")));
    QVERIFY(namedGalaxy.contains(QStringLiteral("void DecorOpt_ShowAllUnits()")));
    QVERIFY(namedGalaxy.contains(QStringLiteral("libNtve_gf_ShowHideUnit(u, !DecorOpt_UnitInitiallyHidden[DecorOpt_UnitOffset(zoneId) + i]); libNtve_gf_PauseUnit(u, false);")));
    auto namedEntireMap = plan;
    namedEntireMap.zones[2].zoneName = QStringLiteral("Entire map");
    const auto reservedNameGalaxy = planner.generateGalaxy(namedEntireMap, options);
    QCOMPARE(reservedNameGalaxy.count(QStringLiteral("void Create_Entire_Map()")), 1);
    QCOMPARE(reservedNameGalaxy.count(QStringLiteral("void Enter_Entire_Map()")), 1);
    QVERIFY(reservedNameGalaxy.contains(QStringLiteral("void Create_Entire_map_R8()")));
    QVERIFY(galaxy.contains(QStringLiteral("ActorSend(DecorOpt_Actors[slot], \"SetVisibility 0\")")));
    QVERIFY(galaxy.contains(QStringLiteral("ActorSend(DecorOpt_Actors[slot], \"SetVisibility 1\")")));
#ifdef SC2DH_USE_STORMLIB
    for (bool sidecars : {false, true}) {
        QTemporaryDir dir;
        QString error;
        const auto path = [&](const QString &name) { return QDir(dir.path()).filePath(name); };
        QVERIFY(createTestMpqArchive(path(QStringLiteral("source.SC2Map")), {
            {QStringLiteral("Objects"),objects},
            {QStringLiteral("MapScript.galaxy"),QByteArrayLiteral("include \"TriggerLibs/NativeLib\"\nvoid InitMap() {}\n")},
            {QStringLiteral("ComponentList.SC2Components"),QByteArrayLiteral("<Components><DataComponent Type=\"gada\"/></Components>")}
        }, &error));
        DecorOptimizedMapRequest request;
        request.sourceArchivePath = path(QStringLiteral("source.SC2Map"));
        request.outputArchivePath = path(QStringLiteral("converted.SC2Map"));
        request.zones = zones;
        request.galaxyOptions = options;
        QCOMPARE(request.writeRestoreSidecars, false);
        request.writeRestoreSidecars = sidecars;
        const auto converted = DecorationMapCopyService().createOptimizedCopy(request);
        QVERIFY2(converted.success, qPrintable(converted.error));
        Sc2Archive archive;
        QByteArray runtime;
        QVERIFY(archive.load(request.outputArchivePath, &error));
        QVERIFY(archive.readEntry(QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), &runtime, &error));
        QCOMPARE(runtime.contains("// SC2DH identities v2"), !sidecars);
        QByteArray importMetadata;
        QCOMPARE(archive.readEntry(QStringLiteral("sc2dh/decor_import.xml"), &importMetadata, &error), sidecars);
        QByteArray restoreBackup;
        QCOMPARE(archive.readEntry(QStringLiteral("sc2dh/decor_restore_v1.json"), &restoreBackup, &error), sidecars);
        const QString noJson = path(QStringLiteral("without-json.SC2Map"));
        QVERIFY(archive.saveCopy(noJson, {}, sidecars ? QStringList{QStringLiteral("sc2dh/decor_restore_v1.json")} : QStringList{}, &error));
        auto repeated = request;
        repeated.sourceArchivePath = request.outputArchivePath;
        repeated.outputArchivePath = path(QStringLiteral("repeated.SC2Map"));
        QVERIFY(!DecorationMapCopyService().createOptimizedCopy(repeated).success);
        const auto restored = DecorationMapCopyService().restoreGalaxyCopy({noJson,path(QStringLiteral("restored.SC2Map"))});
        QVERIFY2(restored.success, qPrintable(restored.error));
        QCOMPARE(restored.restoredDoodads, 3);
        QVERIFY(archive.load(restored.outputArchivePath, &error));
        QVERIFY(!archive.readEntry(QStringLiteral("sc2dh/decor_import.xml"), &importMetadata, &error));
    }
#endif
}

void CoreTests::decorationStreamingPreservesExactAngleLiterals()
{
    using namespace sc2dh::decor;
    DecorationStreamingPlanner planner;
    const QByteArray original(
        "<PlacedObjects>"
        "<ObjectDoodad Id=\"1\" Type=\"Wall\" Position=\"10,20,0\" Rotation=\"6.2541\" Pitch=\"5.672\" Roll=\"0.47\"/>"
        "<ObjectDoodad Id=\"2\" Type=\"Wall\" Position=\"11,20,0\" Rotation=\"-7.853981633974483\" Pitch=\"1.5707963267948966\" Roll=\"-.25\"/>"
        "<ObjectDoodad Id=\"3\" Type=\"Wall\" Position=\"12,20,0\" Rotation=\"1e-8\" Pitch=\"12.566370614359172\" Roll=\"0.000000000\"/>"
        "<ObjectDoodad Id=\"4\" Type=\"Wall\" Position=\"13,20,0\"/>"
        "<ObjectUnit Id=\"5\" UnitType=\"Marine\" Player=\"10\" Position=\"14,20,0\" Rotation=\"5.6337\"/>"
        "<ObjectUnit Id=\"6\" UnitType=\"Marine\" Player=\"10\" Position=\"15,20,0\" Rotation=\"-1e-8\"/>"
        "<ObjectUnit Id=\"7\" UnitType=\"Marine\" Player=\"10\" Position=\"16,20,0\"/>"
        "</PlacedObjects>");
    const QVector<DecorZone> zones{{1,QStringLiteral("Area"),0,0,50,50}};
    const auto artifacts = planner.createOptimizedArtifacts(original,zones);
    QVERIFY(artifacts.valid);
    QByteArray restored;
    QString error;
    int doodads = 0, units = 0;
    QVERIFY2(planner.restoreObjectsFromGalaxy(artifacts.optimizedObjectsBytes,artifacts.galaxySource,
                                             &restored,&doodads,&units,&error),qPrintable(error));
    QCOMPARE(doodads,4);
    QCOMPARE(units,3);
    pugi::xml_document sourceDoc, restoredDoc;
    QVERIFY(sourceDoc.load_buffer(original.constData(),size_t(original.size())));
    QVERIFY(restoredDoc.load_buffer(restored.constData(),size_t(restored.size())));
    for (const auto node : sourceDoc.document_element().children()) {
        const auto other = restoredDoc.document_element().find_child_by_attribute("Id",node.attribute("Id").value());
        QVERIFY(other);
        for (const char *field : {"Rotation","Pitch","Roll"}) {
            QCOMPARE(bool(other.attribute(field)),bool(node.attribute(field)));
            QCOMPARE(QByteArray(other.attribute(field).value()),QByteArray(node.attribute(field).value()));
        }
    }
    // Editing just one of the two representations cannot silently restore a
    // stale source angle. The import must fail without changing its output.
    const QByteArray sentinel("unchanged");
    for (const auto &replacement : {qMakePair(QStringLiteral("6.2541,5.672,0.47"),QStringLiteral("6.2542,5.672,0.47")),
                                   qMakePair(QStringLiteral("5.6337\""),QStringLiteral("5.6338\""))}) {
        auto edited = artifacts.galaxySource;
        QVERIFY(edited.contains(replacement.first));
        edited.replace(replacement.first,replacement.second);
        restored = sentinel;
        QVERIFY(!planner.restoreObjectsFromGalaxy(artifacts.optimizedObjectsBytes,edited,&restored,&doodads,&units,&error));
        QCOMPARE(restored,sentinel);
    }
    // Real legacy payloads have only three actor-transform words and a
    // numeric facing. Keep those importable, with their original precision.
    auto legacy = artifacts.galaxySource;
    legacy.replace(QRegularExpression(QStringLiteral(R"re((a = DecorOpt_CreateActor\([^\n]+, "[^ ]+ [^ ]+ [^ ]+) [^" ]+("\);))re")),QStringLiteral("\\1\\2"));
    legacy.replace(QRegularExpression(QStringLiteral(R"re((DecorOpt_CreateUnit\([^\n]+, )"([^" ]+) [^" ]+"(\);))re")),QStringLiteral("\\1\\2\\3"));
    QVERIFY2(planner.restoreObjectsFromGalaxy(artifacts.optimizedObjectsBytes,legacy,&restored,&doodads,&units,&error),qPrintable(error));
    QCOMPARE(doodads,4);
    QCOMPARE(units,3);
}

void CoreTests::decorationStreamingPreservesActorOrientation()
{
    sc2dh::decor::DecorationStreamingPlanner planner;
    const QVector<sc2dh::decor::DecorZone> zones = {
        {1, QStringLiteral("Map_1"), 0.0, 0.0, 50.0, 50.0}
    };
    const QVector<QVector<double>> cases = {
        {0.0, 0.0, 0.0}, {90.0, 0.0, 0.0}, {180.0, 0.0, 0.0},
        {270.0, 0.0, 0.0}, {-180.0, 0.0, 0.0}, {720.0, 0.0, 0.0},
        {-450.0, 0.0, 0.0}, {244.441361, 0.0, 0.0}, {213.667421, 0.0, 0.0},
        {350.999345, 0.0, 0.0}, {313.877739, 0.0, 0.0}, {267.632964, 0.0, 0.0},
        {90.0, 10.0, -20.0}, {0.0, 35.0, 0.0}, {0.0, 0.0, 35.0},
        {0.0, 90.0, 0.0}, {0.0, 0.0, 90.0},
        {137.0, -31.0, 46.0}, {270.0, 90.0, -90.0},
        // KSP-3 Aiur_Temple_Bigwalls (Objects radians, not UI's -90 offset).
        {6.2541 * 180.0 / 3.14159265358979323846,
         5.672 * 180.0 / 3.14159265358979323846, 0.0},
        {268.34, 234.99, 270.0}
    };
    constexpr double radiansPerDegree = 3.14159265358979323846 / 180.0;
    for (const auto &angles : cases) {
        const QByteArray objects = QStringLiteral(
            "ObjectDoodad { Id = 1 Type = \"TreeVisual\" Position = (10, 20, 0) "
            "Rotation = %1 Pitch = %2 Roll = %3 }\n")
            .arg(QString::number(angles[0] * radiansPerDegree, 'g', 17),
                 QString::number(angles[1] * radiansPerDegree, 'g', 17),
                 QString::number(angles[2] * radiansPerDegree, 'g', 17)).toUtf8();
        const auto plan = planner.buildPlan(objects, zones);
        QCOMPARE(plan.zones.at(0).doodadIndices.size(), 1);
        const QString galaxy = planner.generateGalaxy(plan);
        QVERIFY(!galaxy.contains(QStringLiteral("SetRotationYPR")));
        const QRegularExpression rotation(QStringLiteral(R"re("10.0,20.0,0.0 ([^"]+)")re"));
        const auto match = rotation.match(galaxy);
        QVERIFY(match.hasMatch());
        QString basis = match.captured(1).section(QLatin1Char(' '),0,1);
        basis.replace(QLatin1Char(' '), QLatin1Char(','));
        const QStringList values = basis.split(QLatin1Char(','));
        QCOMPARE(values.size(), 6);
        const double fx = values[0].toDouble(), fy = values[1].toDouble(), fz = values[2].toDouble();
        const double ux = values[3].toDouble(), uy = values[4].toDouble(), uz = values[5].toDouble();
        // Native XML field trace: Pitch -> DTO +0x34 -> X rotation,
        // Roll -> DTO +0x38 -> Y rotation. Compose qZ(yaw)*qX(pitch)*qY(roll).
        // Reconstruct SetRotation's actual model basis: right=(-forward)xup,
        // model Y=-forward, model Z=up. MakeModelFaceAngle's heading convention
        // would add 90 degrees here even for an unrotated source doodad.
        const double sy = std::sin(angles[0] * radiansPerDegree / 2);
        const double cy = std::cos(angles[0] * radiansPerDegree / 2);
        const double sp = std::sin(angles[1] * radiansPerDegree / 2);
        const double cp = std::cos(angles[1] * radiansPerDegree / 2);
        const double sr = std::sin(angles[2] * radiansPerDegree / 2);
        const double cr = std::cos(angles[2] * radiansPerDegree / 2);
        const double x = cy * sp * cr - sy * cp * sr;
        const double y = cy * cp * sr + sy * sp * cr;
        const double z = sy * cp * cr + cy * sp * sr;
        const double w = cy * cp * cr - sy * sp * sr;
        const QVector<double> expected = {
            1 - 2*(y*y + z*z), 2*(x*y + z*w), 2*(x*z - y*w),
            2*(x*y - z*w), 1 - 2*(x*x + z*z), 2*(y*z + x*w),
            2*(x*z + y*w), 2*(y*z - x*w), 1 - 2*(x*x + y*y)
        };
        const QVector<double> actual = {
            uy*fz - uz*fy, uz*fx - ux*fz, ux*fy - uy*fx,
            -fx, -fy, -fz, ux, uy, uz
        };
        // Hard-coded axis checks independently catch a swapped XML mapping.
        if (angles == QVector<double>{0.0, 90.0, 0.0}) {
            QVERIFY(std::abs(fx) < 2e-6 && std::abs(fy) < 2e-6 && std::abs(fz + 1) < 2e-6);
            QVERIFY(std::abs(ux) < 2e-6 && std::abs(uy + 1) < 2e-6 && std::abs(uz) < 2e-6);
        } else if (angles == QVector<double>{0.0, 0.0, 90.0}) {
            QVERIFY(std::abs(fx) < 2e-6 && std::abs(fy + 1) < 2e-6 && std::abs(fz) < 2e-6);
            QVERIFY(std::abs(ux - 1) < 2e-6 && std::abs(uy) < 2e-6 && std::abs(uz) < 2e-6);
        }
        for (int i = 0; i < actual.size(); ++i) {
            QVERIFY2(std::abs(actual[i] - expected[i]) < 2e-14,
                     qPrintable(QStringLiteral("Model orientation differs at yaw=%1 pitch=%2 roll=%3, element %4")
                         .arg(angles[0]).arg(angles[1]).arg(angles[2]).arg(i)));
        }
    }
}

void CoreTests::decorationStreamingKeepsExternallyReferencedDoodadsStatic()
{
    const QByteArray objects = QByteArrayLiteral(
        "ObjectDoodad { Id = 41 Name = \"ReferencedVisual\" Type = \"TreeVisual\" Position = (10, 10, 0) }\n"
        "ObjectDoodad { Id = 42 Name = \"FreeVisual\" Type = \"TreeVisual\" Position = (20, 10, 0) }\n");
    const QVector<sc2dh::decor::DecorZone> zones = {
        {1, QStringLiteral("ZoneA"), 0.0, 0.0, 50.0, 50.0}
    };
    sc2dh::decor::DecorationSafetyContext safety;
    safety.referenceFilesByDoodadKey.insert(QStringLiteral("referencedvisual"),
                                            {QStringLiteral("MapScript.galaxy")});

    sc2dh::decor::DecorationStreamingPlanner planner;
    const sc2dh::decor::DecorationOptimizedArtifacts artifacts =
        planner.createOptimizedArtifacts(objects, zones, safety);

    QVERIFY2(artifacts.valid, qPrintable(artifacts.warnings.join(QStringLiteral("; "))));
    QCOMPARE(artifacts.removedDoodadIndices.size(), 1);
    const QString optimizedObjects = QString::fromUtf8(artifacts.optimizedObjectsBytes);
    QVERIFY(optimizedObjects.contains(QStringLiteral("ReferencedVisual")));
    QVERIFY(!optimizedObjects.contains(QStringLiteral("FreeVisual")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("FreeVisual"))
            || artifacts.galaxySource.contains(QStringLiteral("TreeVisual")));
    QVERIFY(!artifacts.galaxySource.contains(QStringLiteral("ReferencedVisual")));

    const sc2dh::decor::DoodadPlacement &referenced = artifacts.plan.doodads.at(0);
    QVERIFY(!referenced.dynamicCandidate);
    QVERIFY(referenced.staticOnlyReason.contains(QStringLiteral("pathing/gameplay dependency")));
    QCOMPARE(referenced.safetyReferenceFiles, QStringList{QStringLiteral("MapScript.galaxy")});
}

void CoreTests::decorationStreamingSupportsManualAssignmentOverrides()
{
    const QByteArray objects = QByteArrayLiteral(
        "ObjectDoodad { Id = 61 Name = \"AutoLeft\" Type = \"TreeVisual\" Position = (10, 10, 0) }\n"
        "ObjectDoodad { Id = 62 Name = \"ManualRight\" Type = \"RockVisual\" Position = (15, 10, 0) }\n"
        "ObjectDoodad { Id = 63 Name = \"KeepStatic\" Type = \"GrassVisual\" Position = (110, 10, 0) }\n");
    const QVector<sc2dh::decor::DecorZone> zones = {
        {1, QStringLiteral("Left"), 0.0, 0.0, 50.0, 50.0},
        {2, QStringLiteral("Right"), 100.0, 0.0, 150.0, 50.0}
    };

    sc2dh::decor::DecorationSafetyContext safety;
    safety.forcedZoneByDoodadKey.insert(QStringLiteral("manualright"), 2);
    safety.excludedDoodadKeys.insert(QStringLiteral("keepstatic"));

    sc2dh::decor::DecorationStreamingPlanner planner;
    const sc2dh::decor::DecorationOptimizedArtifacts artifacts =
        planner.createOptimizedArtifacts(objects, zones, safety);

    QVERIFY2(artifacts.valid, qPrintable(artifacts.warnings.join(QStringLiteral("; "))));
    QCOMPARE(artifacts.plan.zones.size(), 2);
    QCOMPARE(artifacts.plan.zones.at(0).doodadIndices.size(), 1);
    QCOMPARE(artifacts.plan.zones.at(1).doodadIndices.size(), 1);
    QCOMPARE(artifacts.plan.doodads.at(artifacts.plan.zones.at(0).doodadIndices.first()).name,
             QStringLiteral("AutoLeft"));
    const int manualIndex = artifacts.plan.zones.at(1).doodadIndices.first();
    QCOMPARE(artifacts.plan.doodads.at(manualIndex).name, QStringLiteral("ManualRight"));
    QCOMPARE(artifacts.plan.doodads.at(manualIndex).forcedZoneId, 2);

    QCOMPARE(artifacts.plan.staticOnlyDoodads.size(), 1);
    const sc2dh::decor::DoodadPlacement &excluded =
        artifacts.plan.doodads.at(artifacts.plan.staticOnlyDoodads.first());
    QCOMPARE(excluded.name, QStringLiteral("KeepStatic"));
    QVERIFY(excluded.userExcluded);
    QVERIFY(excluded.staticOnlyReason.contains(QStringLiteral("excluded by user")));

    const QString optimizedObjects = QString::fromUtf8(artifacts.optimizedObjectsBytes);
    QVERIFY(!optimizedObjects.contains(QStringLiteral("AutoLeft")));
    QVERIFY(!optimizedObjects.contains(QStringLiteral("ManualRight")));
    QVERIFY(optimizedObjects.contains(QStringLiteral("KeepStatic")));
    QCOMPARE(artifacts.removedDoodadIndices.size(), 2);

    const QString galaxy = artifacts.galaxySource;
    const qsizetype zone2Start = galaxy.indexOf(QStringLiteral("void DecorOpt_Load_Game_area_2()"));
    QVERIFY(zone2Start >= 0);
    const qsizetype zone2End = galaxy.indexOf(QStringLiteral("void Clear_Game_area_2()"), zone2Start);
    QVERIFY(zone2End > zone2Start);
    const QString zone2Body = galaxy.mid(zone2Start, zone2End - zone2Start);
    QVERIFY(zone2Body.contains(QStringLiteral("DecorOpt_CreatePart_2_0();")));
    const qsizetype zone2HelperStart = galaxy.indexOf(QStringLiteral("void DecorOpt_CreatePart_2_0()"));
    QVERIFY(zone2HelperStart >= 0);
    const qsizetype zone2HelperEnd = galaxy.indexOf(QStringLiteral("\n}\n"), zone2HelperStart);
    QVERIFY(zone2HelperEnd > zone2HelperStart);
    QVERIFY(galaxy.mid(zone2HelperStart, zone2HelperEnd - zone2HelperStart)
                .contains(QStringLiteral("\"RockVisual\"")));
    QVERIFY(!galaxy.contains(QStringLiteral("GrassVisual")));
}

void CoreTests::decorationStreamingSupportsSparseZoneIds()
{
    const QByteArray objects = QByteArrayLiteral(
        "ObjectDoodad { Id = 71 Name = \"SparseLeft\" Type = \"TreeVisual\" Position = (10, 10, 0) }\n"
        "ObjectDoodad { Id = 72 Name = \"SparseRight\" Type = \"RockVisual\" Position = (110, 10, 0) }\n");
    const QVector<sc2dh::decor::DecorZone> zones = {
        {10, QStringLiteral("Left"), 0.0, 0.0, 50.0, 50.0},
        {20, QStringLiteral("Right"), 100.0, 0.0, 150.0, 50.0}
    };

    sc2dh::decor::GalaxyGenerationOptions options;
    options.functionPrefix = QStringLiteral("NAME_OUT_FUNK");
    const sc2dh::decor::DecorationStreamingPlanner planner;
    const sc2dh::decor::DecorationStreamingPlan plan = planner.buildPlan(objects, zones);
    const QString galaxy = planner.generateGalaxy(plan, options);

    QVERIFY(galaxy.contains(QStringLiteral("const int DecorOpt_ZoneCount = 20;")));
    QVERIFY(galaxy.contains(QStringLiteral("actorscope[3] DecorOpt_Scopes;")));
    QVERIFY(!galaxy.contains(QStringLiteral("actor[21]")));
    QVERIFY(galaxy.contains(QStringLiteral("if (zoneId == 10) { return 0; }")));
    QVERIFY(galaxy.contains(QStringLiteral("if (zoneId == 20) { return 1; }")));
    QVERIFY(galaxy.contains(QStringLiteral("void Create_NAME_OUT_FUNK_10()")));
    QVERIFY(galaxy.contains(QStringLiteral("void Create_NAME_OUT_FUNK_20()")));
    QVERIFY(galaxy.contains(QStringLiteral("if (zoneId == 20) { DecorOpt_Load_NAME_OUT_FUNK_20(); return; }")));
    QVERIFY(!galaxy.contains(QStringLiteral("_Batch_")));
    QStringList errors;
    QVERIFY2(planner.validateGeneratedGalaxy(galaxy, &errors), qPrintable(errors.join(QStringLiteral("; "))));
}

void CoreTests::decorationStreamingRejectsInvalidGalaxyOptions()
{
    const QByteArray objects = QByteArrayLiteral(
        "ObjectDoodad { Id = 51 Name = \"Visual\" Type = \"TreeVisual\" Position = (10, 10, 0) }\n");
    sc2dh::decor::GalaxyGenerationOptions options;
    options.functionPrefix = QStringLiteral("1 Bad Prefix");
    options.batchLimit = 0;
    const QVector<sc2dh::decor::DecorZone> zones = {
        {0, QStringLiteral("Invalid"), 0.0, 0.0, 50.0, 50.0},
        {0, QStringLiteral("DuplicateInvalid"), 0.0, 0.0, 50.0, 50.0}
    };

    const sc2dh::decor::DecorationOptimizedArtifacts artifacts =
        sc2dh::decor::DecorationStreamingPlanner().createOptimizedArtifacts(objects, zones, options);

    QVERIFY(!artifacts.valid);
    const QString warnings = artifacts.warnings.join(QStringLiteral("\n"));
    QVERIFY(warnings.contains(QStringLiteral("function prefix")));
    QVERIFY(warnings.contains(QStringLiteral("batch limit")));
    QVERIFY(warnings.contains(QStringLiteral("zone id must be positive")));
    QVERIFY(warnings.contains(QStringLiteral("zone id is duplicated")));
}

void CoreTests::decorationStreamingPreservesNullableTintAndTerrainObjects()
{
    const QByteArray objects = QByteArrayLiteral(
        "<PlacedObjects Version=\"27\">\n"
        " <ObjectDoodad Id=\"1\" Type=\"RainEmitterMedium\" Position=\"10,10,0\" TintColor=\"NULL 100.000000\"/>\n"
        " <ObjectDoodad Id=\"2\" Type=\"StarShipAdun_Turret\" Position=\"11,10,0\" TintColor=\"NULL 10\"/>\n"
        " <ObjectDoodad Id=\"3\" Type=\"LightOmniWhite\" Position=\"12,10,0\" TintColor=\"NULL 0.01\"/>\n"
        " <ObjectDoodad Id=\"4\" Type=\"ColoredTreeVisual\" Position=\"13,10,0\" TintColor=\"255,128,0 1.5\"/>\n"
        " <ObjectDoodad Id=\"5\" Type=\"TreeVisual\" Position=\"14,10,0\" TintColor=\"NULL\"/>\n"
        " <ObjectDoodad Id=\"6\" Type=\"TreeVisual\" Position=\"15,10,0\" TintColor=\"NULL -1\"/>\n"
        " <ObjectDoodad Id=\"7\" Type=\"TreeVisual\" Position=\"16,10,0\" TintColor=\"NULL rubbish\"/>\n"
        " <ObjectDoodad Id=\"8\" Type=\"TreeVisual\" Position=\"17,10,0\" TintColor=\"NULL 1e999\"/>\n"
        " <ObjectDoodad Id=\"9\" Type=\"TerrainObjectStarshipFloraPodDoodadD\" Position=\"18,10,0\"/>\n"
        " <ObjectDoodad Id=\"10\" Type=\"TerrainObjectCollapsingIceMediumDoodad\" Position=\"19,10,0\"/>\n"
        " <ObjectDoodad Id=\"11\" Type=\"StarShipAdun_Turret\" Position=\"20,10,0\"/>\n"
        "</PlacedObjects>\n");
    const QVector<sc2dh::decor::DecorZone> zones{{1, QStringLiteral("Map_1"), 0, 0, 50, 50}};
    sc2dh::decor::DecorationSafetyContext safety;
    safety.referenceFilesByDoodadKey.insert(QStringLiteral("2"), {QStringLiteral("Triggers")});
    safety.referenceFilesByDoodadType.insert(QStringLiteral("rainemittermedium"), {QStringLiteral("MapScript.galaxy")});
    const auto artifacts = sc2dh::decor::DecorationStreamingPlanner().createOptimizedArtifacts(objects, zones, safety);
    QVERIFY2(artifacts.valid, qPrintable(artifacts.warnings.join(QStringLiteral("; "))));
    QCOMPARE(artifacts.removedDoodadIndices, (QVector<int>{3, 8, 9}));
    QCOMPARE(artifacts.plan.zones.at(0).nativeVisibilityDoodadIndices, (QVector<int>{2, 4, 10}));
    const auto &galaxy = artifacts.galaxySource;
    QVERIFY(!galaxy.contains(QStringLiteral("SetTintColor {NULL")));
    QVERIFY(!galaxy.contains(QStringLiteral("StarShipAdun_Turret")));
    QVERIFY(galaxy.contains(QStringLiteral("ActorFromDoodad(DoodadFromId(11))")));
    QVERIFY(galaxy.contains(QStringLiteral("ActorFromDoodad(DoodadFromId(3))")));
    QVERIFY(!galaxy.contains(QStringLiteral("ActorFromDoodad(DoodadFromId(2))")));
    QVERIFY(!galaxy.contains(QStringLiteral("ActorFromDoodad(DoodadFromId(1))")));
    QVERIFY(galaxy.contains(QStringLiteral("DecorOpt_ShowNativeRegion(target);")));
    QVERIFY(galaxy.contains(QStringLiteral("DecorOpt_SetNativeZoneVisible(zoneId, false);")));
    QVERIFY(!galaxy.contains(QStringLiteral("Color(100.0, 100.0, 100.0)")));
    QVERIFY(galaxy.contains(QStringLiteral("libNtve_gf_SetTintColor(Color(100.0, 50.196078, 0.0), 1.5, 0.0)")));
    QVERIFY(galaxy.contains(QStringLiteral("TerrainObjectStarshipFloraPodDoodadD")));
    QVERIFY(galaxy.contains(QStringLiteral("TerrainObjectCollapsingIceMediumDoodad")));
    for (int index : {0, 1, 2, 4, 5, 6, 7, 10})
        QVERIFY(artifacts.optimizedObjectsBytes.contains(artifacts.plan.doodads.at(index).rawSource.toUtf8()));
    QCOMPARE(artifacts.plan.doodads.at(10).staticOnlyReason,
             QStringLiteral("Static-only: disabled Custom Color (NULL tint) cannot be recreated safely."));
    QVERIFY(artifacts.roundTripVerified);
    QVERIFY(artifacts.outsideScopePreserved);
    auto forcedSafety = safety;
    forcedSafety.forcedZoneByDoodadKey.insert(QStringLiteral("11"), 2);
    const QVector<sc2dh::decor::DecorZone> forcedZones{
        zones.at(0), {2, QStringLiteral("Other"), 100, 100, 150, 150}};
    const auto forcedPlan = sc2dh::decor::DecorationStreamingPlanner().buildPlan(objects, forcedZones, forcedSafety);
    QCOMPARE(forcedPlan.zones.at(1).nativeVisibilityDoodadIndices, (QVector<int>{10}));
    auto explicitNativeSafety = safety;
    explicitNativeSafety.nativeVisibilityReferencedDoodadKeys.insert(QStringLiteral("1"));
    explicitNativeSafety.nativeVisibilityReferencedDoodadKeys.insert(QStringLiteral("2"));
    const auto explicitNativePlan = sc2dh::decor::DecorationStreamingPlanner().buildPlan(objects, zones, explicitNativeSafety);
    QVERIFY(explicitNativePlan.zones.at(0).nativeVisibilityDoodadIndices.contains(0));
    QVERIFY(!explicitNativePlan.zones.at(0).nativeVisibilityDoodadIndices.contains(1));
    QByteArray restoredCurrent;
    int doodads = 0, units = 0;
    QString error;
    sc2dh::decor::DecorationStreamingPlanner planner;
    QVERIFY2(planner.restoreObjectsFromGalaxy(artifacts.optimizedObjectsBytes, galaxy,
                                               &restoredCurrent, &doodads, &units, &error), qPrintable(error));
    QCOMPARE(doodads, 3);
}

void CoreTests::decorationStreamingRecreatesExplicitNullableTintTypeSafely()
{
    const QByteArray objects = QByteArrayLiteral(
        "<PlacedObjects Version=\"27\">"
        "<ObjectDoodad Id=\"1\" Type=\"StarShipAdun_Turret\" Position=\"10,10,0\" TintColor=\"NULL 10\"/>"
        "<ObjectDoodad Id=\"2\" Type=\"StarShipAdun_Turret\" Position=\"12,10,0\"/>"
        "</PlacedObjects>");
    const QVector<sc2dh::decor::DecorZone> zones{{1, QStringLiteral("Adun"), 0, 0, 20, 20}};
    sc2dh::decor::DecorationSafetyContext safety;
    safety.recreateNullableTintTypes.insert(QStringLiteral("starshipadun_turret"));
    sc2dh::decor::DecorationStreamingPlanner planner;
    const auto recreated = planner.createOptimizedArtifacts(objects, zones, safety);
    QVERIFY2(recreated.valid, qPrintable(recreated.warnings.join(QStringLiteral("; "))));
    QCOMPARE(recreated.removedDoodadIndices, (QVector<int>{0, 1}));
    QVERIFY(recreated.plan.zones.at(0).nativeVisibilityDoodadIndices.isEmpty());
    QCOMPARE(recreated.galaxySource.count(QStringLiteral("DecorOpt_CreateActor(1, \"StarShipAdun_Turret\"")), 2);
    QVERIFY(!recreated.galaxySource.contains(QStringLiteral("SetTintColor {NULL")));
    QByteArray restored;
    int doodads = 0, units = 0;
    QString error;
    QVERIFY2(planner.restoreObjectsFromGalaxy(recreated.optimizedObjectsBytes, recreated.galaxySource,
                                               &restored, &doodads, &units, &error), qPrintable(error));
    QCOMPARE(doodads, 2);
    QVERIFY(restored.contains("TintColor=\"NULL 10\""));

    safety.referenceFilesByDoodadKey.insert(QStringLiteral("1"), {QStringLiteral("Triggers")});
    const auto referenced = planner.createOptimizedArtifacts(objects, zones, safety);
    QVERIFY(!referenced.valid);
    QVERIFY(referenced.removedDoodadIndices.isEmpty());
    QCOMPARE(referenced.plan.staticOnlyDoodads.size(), 2);
    QVERIFY(referenced.warnings.join(QLatin1Char(' ')).contains(QStringLiteral("was refused")));

    safety.referenceFilesByDoodadKey.clear();
    safety.referenceFilesByDoodadType.insert(QStringLiteral("starshipadun_turret"), {QStringLiteral("MapScript.galaxy")});
    const auto typeReferenced = planner.createOptimizedArtifacts(objects, zones, safety);
    QVERIFY(!typeReferenced.valid);
    QVERIFY(typeReferenced.removedDoodadIndices.isEmpty());
    safety.recreateReferencedNullableTintTypes.insert(QStringLiteral("starshipadun_turret"));
    const auto bridgedType = planner.createOptimizedArtifacts(objects, zones, safety);
    QVERIFY2(bridgedType.valid, qPrintable(bridgedType.warnings.join(QStringLiteral("; "))));
    QCOMPARE(bridgedType.removedDoodadIndices, (QVector<int>{0, 1}));
    QCOMPARE(bridgedType.plan.bridgedDoodads, (QVector<int>{0, 1}));
    QVERIFY(bridgedType.galaxySource.contains(QStringLiteral("DecorOpt_BridgedActor_1 = a;")));
    QVERIFY(bridgedType.galaxySource.contains(QStringLiteral("DecorOpt_BridgedActor_2 = a;")));
    QVERIFY(!bridgedType.galaxySource.contains(QStringLiteral("SetTintColor {NULL")));
    safety.referenceFilesByDoodadKey.insert(QStringLiteral("2"), {QStringLiteral("Triggers")});
    const auto unsafeBridgedType = planner.createOptimizedArtifacts(objects, zones, safety);
    QVERIFY(!unsafeBridgedType.valid);
    QVERIFY(unsafeBridgedType.removedDoodadIndices.isEmpty());
    safety.referenceFilesByDoodadKey.clear();
    safety.recreateReferencedNullableTintTypes.clear();
    safety.referenceFilesByDoodadType.clear();
    const QVector<sc2dh::decor::DecorZone> narrowZone{{1, QStringLiteral("Adun"), 0, 0, 11, 20}};
    const auto outside = planner.createOptimizedArtifacts(objects, narrowZone, safety);
    QVERIFY(!outside.valid);
    QVERIFY(outside.removedDoodadIndices.isEmpty());

    const QByteArray generator = QByteArrayLiteral(
        "<PlacedObjects Version=\"27\"><ObjectDoodad Id=\"66268824\" "
        "Type=\"AiurTempleAdunGeneratorDoodadWork\" Position=\"103.5,186.5,10.0627\" "
        "Scale=\"2,2,2\" TeamColor=\"6\" TintColor=\"NULL 100.000000\"/></PlacedObjects>");
    const QVector<sc2dh::decor::DecorZone> adunZone{{8, QStringLiteral("Map_3"), 80, 170, 130, 210}};
    sc2dh::decor::DecorationSafetyContext adunSafety;
    adunSafety.referenceFilesByDoodadType.insert(QStringLiteral("aiurtempleadungeneratordoodadwork"),
                                                  {QStringLiteral("MapScript.galaxy"), QStringLiteral("Triggers")});
    adunSafety.recreateNullableTintDoodadKeys.insert(QStringLiteral("66268824"));
    const auto bridged = planner.createOptimizedArtifacts(generator, adunZone, adunSafety);
    QVERIFY2(bridged.valid, qPrintable(bridged.warnings.join(QStringLiteral("; "))));
    QCOMPARE(bridged.removedDoodadIndices, (QVector<int>{0}));
    QCOMPARE(bridged.plan.bridgedDoodads, (QVector<int>{0}));
    QVERIFY(bridged.galaxySource.contains(QStringLiteral("DecorOpt_SendMessageToDoodadsInRegion")));
    QVERIFY(bridged.galaxySource.contains(QStringLiteral("DecorOpt_PlayAnimationOnDoodadsInRegion")));
    QVERIFY(bridged.galaxySource.contains(QStringLiteral("DecorOpt_BridgedActor_66268824 = a;")));
    QVERIFY(bridged.galaxySource.contains(QStringLiteral("a = DecorOpt_BridgedActor_66268824;")));
    QVERIFY(!bridged.galaxySource.contains(QStringLiteral("SetTintColor {NULL")));
    QVERIFY(!bridged.optimizedObjectsBytes.contains("Id=\"66268824\""));
    QByteArray restoredGenerator;
    QVERIFY2(planner.restoreObjectsFromGalaxy(bridged.optimizedObjectsBytes, bridged.galaxySource,
                                               &restoredGenerator, &doodads, &units, &error), qPrintable(error));
    QVERIFY(restoredGenerator.contains("TintColor=\"NULL 100.000000\""));
    const QByteArray mixedGenerators = QByteArrayLiteral(
        "<PlacedObjects Version=\"27\">"
        "<ObjectDoodad Id=\"66268824\" Type=\"AiurTempleAdunGeneratorDoodadWork\" "
        "Position=\"103.5,186.5,10\" TintColor=\"NULL 100.000000\"/>"
        "<ObjectDoodad Id=\"773845102\" Type=\"AiurTempleAdunGeneratorDoodadWork\" "
        "Position=\"119.5,192.5,10\"/>"
        "<ObjectDoodad Id=\"1814269951\" Type=\"AiurTempleAdunGeneratorDoodadWork\" "
        "Position=\"121,163,8\"/>"
        "</PlacedObjects>");
    auto mixedSafety = adunSafety;
    mixedSafety.excludedDoodadKeys.insert(QStringLiteral("773845102"));
    mixedSafety.recreateNullableTintDoodadKeys.insert(QStringLiteral("1814269951"));
    const QVector<sc2dh::decor::DecorZone> mixedZone{{8, QStringLiteral("Map_3"), 80, 150, 140, 210}};
    const auto mixed = planner.createOptimizedArtifacts(mixedGenerators, mixedZone, mixedSafety);
    QVERIFY2(mixed.valid, qPrintable(mixed.warnings.join(QStringLiteral("; "))));
    QCOMPARE(mixed.removedDoodadIndices, (QVector<int>{0, 2}));
    QCOMPARE(mixed.plan.bridgedDoodads, (QVector<int>{0, 2}));
    QVERIFY(mixed.optimizedObjectsBytes.contains("Id=\"773845102\""));
    QVERIFY(!mixed.optimizedObjectsBytes.contains("Id=\"1814269951\""));
    QVERIFY(!mixed.galaxySource.contains(QStringLiteral("SetTintColor {NULL")));
    QVERIFY2(planner.restoreObjectsFromGalaxy(mixed.optimizedObjectsBytes, mixed.galaxySource,
                                              &restoredGenerator, &doodads, &units, &error), qPrintable(error));
    QCOMPARE(doodads, 2);
    QVERIFY(restoredGenerator.contains("Id=\"1814269951\""));
    auto wrongBridge = bridged.galaxySource;
    wrongBridge.replace(QStringLiteral("DecorOpt_BridgedActor_66268824 = a;"),
                        QStringLiteral("DecorOpt_BridgedActor_66268825 = a;"));
    QVERIFY(!planner.restoreObjectsFromGalaxy(bridged.optimizedObjectsBytes, wrongBridge,
                                              &restoredGenerator, &doodads, &units, &error));
    adunSafety.referenceFilesByDoodadKey.insert(QStringLiteral("66268824"), {QStringLiteral("Triggers")});
    const auto protectedGenerator = planner.createOptimizedArtifacts(generator, adunZone, adunSafety);
    QVERIFY(!protectedGenerator.valid);
    QVERIFY(protectedGenerator.removedDoodadIndices.isEmpty());
}

void CoreTests::decorationStreamingBuildsOptimizedObjectsArtifacts()
{
    const QByteArray objects = QByteArrayLiteral(
        "HeaderLine\n"
        "ObjectDoodad { Id = 10 Name = \"VisualLeft\" Type = \"TreeVisual\" Position = (10, 10, 0) Scale = 1 }\n"
        "ObjectDoodad { Id = 11 Name = \"VisualRight\" Type = \"RockVisual\" Position = (110, 10, 0) Scale = 1 }\n"
        "ObjectDoodad { Id = 12 Name = \"GameplayBlocker\" Type = \"PathingBlocker\" Position = (12, 12, 0) Flags = \"Pathing\" }\n"
        "ObjectDoodad { Id = 13 Name = \"Unassigned\" Type = \"TreeVisual\" Position = (500, 500, 0) }\n"
        "ObjectDoodad { Id = 14 Name = \"TintedVisual\" Type = \"TreeVisual\" Position = (15, 15, 0) TintColor = (255, 0, 0) }\n"
        "FooterLine\n");
    const QVector<sc2dh::decor::DecorZone> zones = {
        {1, QStringLiteral("Left"), 0.0, 0.0, 50.0, 50.0},
        {2, QStringLiteral("Right"), 100.0, 0.0, 150.0, 50.0}
    };
    sc2dh::decor::GalaxyGenerationOptions options;
    options.functionPrefix = QStringLiteral("NAME_OUT_FUNK");
    options.batchLimit = 4;

    const sc2dh::decor::DecorationOptimizedArtifacts artifacts =
        sc2dh::decor::DecorationStreamingPlanner().createOptimizedArtifacts(objects, zones, options);

    QVERIFY2(artifacts.valid, qPrintable(artifacts.warnings.join(QStringLiteral("; "))));
    QCOMPARE(artifacts.removedDoodadIndices.size(), 3);
    const QString optimized = QString::fromUtf8(artifacts.optimizedObjectsBytes);
    QVERIFY(optimized.contains(QStringLiteral("HeaderLine")));
    QVERIFY(optimized.contains(QStringLiteral("FooterLine")));
    QVERIFY(!optimized.contains(QStringLiteral("VisualLeft")));
    QVERIFY(!optimized.contains(QStringLiteral("VisualRight")));
    QVERIFY(optimized.contains(QStringLiteral("GameplayBlocker")));
    QVERIFY(optimized.contains(QStringLiteral("Unassigned")));
    QVERIFY(!optimized.contains(QStringLiteral("TintedVisual")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("void Create_NAME_OUT_FUNK_1()")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("void Create_NAME_OUT_FUNK_2()")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("TreeVisual")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("RockVisual")));
    QVERIFY(!artifacts.galaxySource.contains(QStringLiteral("PathingBlocker")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("libNtve_gf_SetTintColor")));
}

void CoreTests::decorationStreamingMovesOnlySimpleUnreferencedUnits()
{
    const QByteArray objects = QByteArrayLiteral(
        "<PlacedObjects Version=\"27\">\n"
        "  <ObjectDoodad Id=\"10\" Type=\"TreeVisual\" Position=\"10,10,0\"/>\n"
        "  <ObjectUnit Id=\"21\" UnitType=\"Marine\" Player=\"5\" Position=\"11,10,0\" Rotation=\"1.5707963267948966\" Scale=\"1,1,1\"/>\n"
        "  <ObjectUnit Id=\"22\" UnitType=\"Marine\" Player=\"5\" Position=\"12,10,0\"/>\n"
        "  <ObjectUnit Id=\"23\" UnitType=\"Marine\" Player=\"5\" Position=\"13,10,0\"><AIFlag Index=\"Guard\"/></ObjectUnit>\n"
        "  <ObjectUnit Id=\"24\" UnitType=\"Marine\" Player=\"5\" Position=\"100,10,0\"/>\n"
        "</PlacedObjects>\n");
    const QVector<sc2dh::decor::DecorZone> zones{{1, QStringLiteral("Game area"), 0, 0, 50, 50}};
    sc2dh::decor::DecorationSafetyContext safety;
    safety.referenceFilesByDoodadKey.insert(QStringLiteral("22"), {QStringLiteral("MapScript.galaxy")});
    const auto artifacts = sc2dh::decor::DecorationStreamingPlanner().createOptimizedArtifacts(
        objects, zones, safety);
    QVERIFY2(artifacts.valid, qPrintable(artifacts.warnings.join(QStringLiteral("; "))));
    QVERIFY2(!artifacts.plan.units.at(0).rawSource.contains(QStringLiteral("Id=\"22\"")),
             qPrintable(artifacts.plan.units.at(0).rawSource));
    QCOMPARE(artifacts.removedDoodadIndices.size(), 1);
    QCOMPARE(artifacts.removedUnitIndices.size(), 1);
    const QString optimized = QString::fromUtf8(artifacts.optimizedObjectsBytes);
    QVERIFY(!optimized.contains(QStringLiteral("Id=\"21\"")));
    for (const QString &id : {QStringLiteral("22"), QStringLiteral("23"), QStringLiteral("24")})
        QVERIFY2(optimized.contains(QStringLiteral("Id=\"%1\"").arg(id)), qPrintable(id + QStringLiteral("\n") + optimized));
    const QString galaxy = artifacts.galaxySource;
    QCOMPARE(galaxy.count(QStringLiteral("void Create_Game_area_1()")), 1);
    QVERIFY(!galaxy.contains(QStringLiteral("_Batch_")));
    QVERIFY(galaxy.contains(QStringLiteral("DecorOpt_CreateUnit(1, \"Marine\", 0, 5, 11.0, 10.0, \"90.0 1.5707963267948966\")")));
    QVERIFY(galaxy.contains(QStringLiteral("UnitRemove(DecorOpt_Units[DecorOpt_UnitOffset(zoneId) + i])")));

    auto keepById = safety;
    keepById.excludedUnitKeys.insert(QStringLiteral("21"));
    const auto byId = sc2dh::decor::DecorationStreamingPlanner().createOptimizedArtifacts(
        objects, zones, keepById);
    QVERIFY(byId.valid);
    QVERIFY(byId.removedUnitIndices.isEmpty());
    QVERIFY(QString::fromUtf8(byId.optimizedObjectsBytes).contains(QStringLiteral("Id=\"21\"")));

    auto keepByType = safety;
    keepByType.excludedUnitTypeKeys.insert(QStringLiteral("marine"));
    const auto byType = sc2dh::decor::DecorationStreamingPlanner().createOptimizedArtifacts(
        objects, zones, keepByType);
    QVERIFY(byType.valid);
    QVERIFY(byType.removedUnitIndices.isEmpty());
    QVERIFY(byType.plan.units.at(0).staticOnlyReason.contains(QStringLiteral("type excluded")));
}

void CoreTests::decorationStreamingUsesRegionNamesAndPreservesForcedPlacement()
{
    const QByteArray objects = QByteArrayLiteral(
        "<PlacedObjects>"
        "<ObjectUnit Id=\"101\" UnitType=\"Immortal\" Player=\"6\" Position=\"20,20,0\" Rotation=\"4.9\" Scale=\"1,1,1\">"
        "<Flag Index=\"ForcePlacement\" Value=\"1\"/></ObjectUnit>"
        "<ObjectUnit Id=\"102\" UnitType=\"Marine\" Player=\"6\" Position=\"60,20,0\"/>"
        "<ObjectUnit Id=\"103\" UnitType=\"Marine\" Player=\"6\" Position=\"90,20,0\"/>"
        "<ObjectUnit Id=\"104\" UnitType=\"Marine\" Player=\"6\" Position=\"22,20,0\">"
        "<Flag Index=\"UnitNoCreate\" Value=\"1\"/></ObjectUnit>"
        "</PlacedObjects>");
    const QVector<sc2dh::decor::DecorZone> zones{
        {8, QStringLiteral("Map_3"), 0, 0, 100, 100},
        {4, QStringLiteral("Map_2"), 0, 0, 75, 75},
        {1, QStringLiteral("Map_1"), 0, 0, 30, 30}
    };
    sc2dh::decor::GalaxyGenerationOptions options;
    options.useRegionNames = true;
    const auto artifacts = sc2dh::decor::DecorationStreamingPlanner().createOptimizedArtifacts(
        objects, zones, sc2dh::decor::DecorationSafetyContext{}, options);
    QVERIFY2(artifacts.valid, qPrintable(artifacts.warnings.join(QStringLiteral("; "))));
    QCOMPARE(artifacts.removedUnitIndices.size(), 3);
    QCOMPARE(artifacts.plan.zones.at(2).unitIndices.size(), 1);
    QCOMPARE(artifacts.plan.zones.at(1).unitIndices.size(), 1);
    QCOMPARE(artifacts.plan.zones.at(0).unitIndices.size(), 1);
    QCOMPARE(artifacts.plan.units.at(artifacts.plan.zones.at(2).unitIndices.first()).id,
             QStringLiteral("101"));
    QVERIFY(artifacts.plan.units.at(0).forcePlacement);
    QVERIFY(!artifacts.plan.units.at(3).dynamicCandidate);
    QVERIFY(QString::fromUtf8(artifacts.optimizedObjectsBytes).contains(QStringLiteral("Id=\"104\"")));
    const QString galaxy = artifacts.galaxySource;
    QVERIFY(galaxy.contains(QStringLiteral("void Create_Map_1()")));
    QVERIFY(galaxy.contains(QStringLiteral("void Create_Map_2()")));
    QVERIFY(galaxy.contains(QStringLiteral("void Create_Map_3()")));
    QVERIFY(galaxy.contains(QStringLiteral("DecorOpt_CreateUnit(1, \"Immortal\", c_unitCreateIgnorePlacement, 6")));
    QVERIFY(!galaxy.contains(QStringLiteral("Create_Game_area_1()")));
}

void CoreTests::decorationStreamingKeepsLargeRegionFunctionsWithinCompilerRange()
{
    sc2dh::decor::DecorationStreamingPlan plan;
    sc2dh::decor::ZoneAssignment zone;
    zone.zoneId = 1;
    zone.zoneName = QStringLiteral("Map_1");
    for (int i = 0; i < 120; ++i) {
        sc2dh::decor::DoodadPlacement doodad;
        doodad.type = QStringLiteral("TreeVisual");
        doodad.x = double(i);
        doodad.y = 10.0;
        plan.doodads << doodad;
        zone.doodadIndices << i;
    }
    plan.zones << zone;
    sc2dh::decor::GalaxyGenerationOptions options;
    options.useRegionNames = true;
    const QString galaxy = sc2dh::decor::DecorationStreamingPlanner().generateGalaxy(plan, options);
    QCOMPARE(galaxy.count(QStringLiteral("void Create_Map_1()")), 1);
    QVERIFY(!galaxy.contains(QStringLiteral("_Batch_")));
    const QRegularExpression helperExpression(
        QStringLiteral("void DecorOpt_CreatePart_1_\\d+\\(\\) \\{([\\s\\S]*?)\\n\\}"));
    auto helpers = helperExpression.globalMatch(galaxy);
    int helperCount = 0;
    while (helpers.hasNext()) {
        const QString body = helpers.next().captured(1);
        QVERIFY(body.size() < 10000);
        QVERIFY(body.count(QStringLiteral("DecorOpt_CreateActor(")) <= 24);
        ++helperCount;
    }
    QCOMPARE(helperCount, 5);
    const qsizetype publicStart = galaxy.indexOf(QStringLiteral("void DecorOpt_Load_Map_1()"));
    QVERIFY(publicStart >= 0);
    const qsizetype publicEnd = galaxy.indexOf(QStringLiteral("\n}"), publicStart);
    const QString publicFunction = galaxy.mid(publicStart, publicEnd - publicStart);
    QCOMPARE(publicFunction.count(QStringLiteral("DecorOpt_CreatePart_1_")), 5);
}

void CoreTests::decorationStreamingKeepsUnrecreatedDoodadPropertiesInObjects()
{
    const QByteArray objects = QByteArrayLiteral(
        "<PlacedObjects>"
        "<ObjectDoodad Id=\"101\" Type=\"SimpleVisual\" Position=\"10,10,0\" Rotation=\"1.57\" Scale=\"1.5,1.5,1.5\">"
        "<Flag Index=\"HeightAbsolute\" Value=\"1\"/></ObjectDoodad>"
        "<ObjectDoodad Id=\"102\" Type=\"VariedVisual\" Position=\"11,10,0\" Variation=\"2\"/>"
        "<ObjectDoodad Id=\"103\" Type=\"TeamVisual\" Position=\"12,10,0\" TeamColor=\"6\"/>"
        "<ObjectDoodad Id=\"104\" Type=\"OffsetVisual\" Position=\"13,10,2\">"
        "<Flag Index=\"HeightAbsolute\" Value=\"1\"/>"
        "<Flag Index=\"HeightOffset\" Value=\"1\"/></ObjectDoodad>"
        "<ObjectDoodad Id=\"105\" Type=\"ForcedVisual\" Position=\"14,10,0\">"
        "<Flag Index=\"ForcePlacement\" Value=\"1\"/></ObjectDoodad>"
        "<ObjectDoodad Id=\"106\" Type=\"BrokenVisual\" Position=\"15,10,0\" Rotation=\"invalid\"/>"
        "<ObjectDoodad Id=\"107\" Type=\"ExtraFlagVisual\" Position=\"16,10,0\">"
        "<Flag Index=\"NoDoodadFootprint\" Value=\"1\"/></ObjectDoodad>"
        "</PlacedObjects>");
    const QVector<sc2dh::decor::DecorZone> zones{{1, QStringLiteral("Area"), 0, 0, 20, 20}};
    const auto artifacts = sc2dh::decor::DecorationStreamingPlanner().createOptimizedArtifacts(objects, zones);
    QVERIFY2(artifacts.valid, qPrintable(artifacts.warnings.join(QStringLiteral("; "))));
    QCOMPARE(artifacts.removedDoodadIndices, (QVector<int>{0, 1, 2, 3, 4, 6}));
    const QString optimized = QString::fromUtf8(artifacts.optimizedObjectsBytes);
    for (int id = 101; id <= 105; ++id)
        QVERIFY(!optimized.contains(QStringLiteral("Id=\"%1\"").arg(id)));
    for (int id = 106; id <= 106; ++id)
        QVERIFY(optimized.contains(QStringLiteral("Id=\"%1\"").arg(id)));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("DecorOpt_CreateActor(1, \"VariedVisual\", 1.0, 1.0, 1.0, 2, -1, \"11.0,10.0,0.0 ")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("DecorOpt_CreateActor(1, \"TeamVisual\", 1.0, 1.0, 1.0, 0, 6, \"12.0,10.0,0.0 ")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral(
        "ActorCreate(scope, actorType, modelLink, IntToString(variation), null)")));
    // A nonzero saved variation must reach ModelSwap even when VariationCount
    // cannot be read; inherited ##id## must be resolved before model lookup.
    const QString galaxy = artifacts.galaxySource;
    const auto modelLookup = galaxy.indexOf(QStringLiteral("modelLink = CatalogFieldValueGet(c_gameCatalogActor"));
    const auto tokenResolution = galaxy.indexOf(QStringLiteral("modelLink = StringReplace(modelLink, actorType, modelToken, modelToken + 5)"));
    const auto creation = galaxy.indexOf(QStringLiteral("a = ActorCreate(scope, actorType, modelLink"));
    const auto swap = galaxy.indexOf(QStringLiteral("ActorSend(a, libNtve_gf_ModelSwap(modelLink, variation))"));
    QVERIFY(modelLookup >= 0 && tokenResolution > modelLookup && creation > tokenResolution && swap > creation);
    QVERIFY(galaxy.contains(QStringLiteral("modelToken = StringFind(modelLink, \"##id##\", true)")));
    QVERIFY(galaxy.contains(QStringLiteral("variation > 0 || variationCount > 1")));
    QVERIFY(galaxy.contains(QStringLiteral("if (modelLink == \"\" && CatalogEntryIsValid(c_gameCatalogModel, actorType)) { modelLink = actorType; }")));
    QVERIFY(galaxy.contains(QStringLiteral("ColorFromIndex(PlayerGetColorIndex(teamColor, false), c_teamColorDiffuse)")));
    QVERIFY(galaxy.contains(QStringLiteral("ColorFromIndex(PlayerGetColorIndex(teamColor, false), c_teamColorEmissive)")));
    QVERIFY(!galaxy.contains(QStringLiteral("ColorFromIndex(teamColor,")));
    QVERIFY(artifacts.plan.doodads.at(5).staticOnlyReason.contains(QStringLiteral("malformed")));
    QVERIFY(artifacts.plan.doodads.at(6).dynamicCandidate);
    QVERIFY(!optimized.contains(QStringLiteral("Id=\"107\"")));
}

void CoreTests::decorationStreamingRejectsLossyPlacementData()
{
    sc2dh::decor::DecorationStreamingPlanner planner;
    const QVector<sc2dh::decor::DecorZone> zones{{1, QStringLiteral("Area"), 0, 0, 50, 50}};
    const QByteArray baseline("<ObjectDoodad Id=\"1\" Type=\"TreeVisual\" Position=\"5,5,0\"/>");
    const QList<QByteArray> badDoodadFields{
        "Position=\"10-20\"", "Position=\"(10,20\"", "Position=\"10,,20\"",
        "Position=\"10,20,0\" Scale=\"1,1,1junk\"", "Position=\"10,20,0\" Rotation=\"1e999\"",
        "Position=\"10,20,0\" TintColor=\"255,0,0junk\"",
        "Position=\"10,20,0\" TintColor=\"255,0,0 1e999\"",
        "Position=\"10,20,0\" Variation=\"256\"", "Position=\"10,20,0\" Variation=\"255\"",
        "Position=\"10,20,0\" TeamColor=\"16\"", "Position=\"10,20,0\" Flags=\"UnknownFlag\"",
        "Position=\"10,20,0\" Rotation=\"\"", "Position=\"10,20,0\" CustomFootprint=\"Other\"",
        "Position=\"10,20,0\" Scale=\"524288\"", "Position=\"10,20,0\" Scale=\"1e100\"",
        "Position=\"10,20,1e100\"", "Position=\"10,20,0\" TintColor=\"NULL 1e100\"",
        "Position=\"10,20,0\" TintColor=\"255,0,0 524288\""};
    const QList<QByteArray> badUnitFields{
        "Position=\"garbage10,20,0\"", "Position=\"10,20,0junk\"",
        "Position=\"10,20,0\" Rotation=\"oops1\"", "Position=\"10,20,0\" Scale=\"1,1,1junk\"",
        "Position=\"10,20,0\" Rotation=\"1e999\"",
         "Position=\"10,20,0\" Rotation=\"\"",
         "Position=\"10-20\"",
        "Position=\"10,20,0\" Rotation=\"1e100\"", "Position=\"524288,20,0\""};
    QList<QByteArray> records;
    for (const auto &fields : badDoodadFields)
        records << "<ObjectDoodad Id=\"2\" Type=\"TreeVisual\" " + fields + "/>";
    for (const auto &fields : badUnitFields)
        records << "<ObjectUnit Id=\"2\" UnitType=\"Marine\" Player=\"6\" " + fields + "/>";
    records << "<ObjectDoodad Id=\"2\" Type=\"TreeVisual\" Position=\"10,20,0\">"
               "<Flag Index=\"HeightAbsolute\" Value=\"0\"/><Flag Index=\"HeightAbsolute\" Value=\"1\"/></ObjectDoodad>";
    records << "<ObjectUnit Id=\"2\" UnitType=\"Marine\" Player=\"6\" Position=\"10,20,0\">"
               "<AIFlag Index=\"Guard\"/></ObjectUnit>";
    for (const auto &record : records) {
        const auto artifacts = planner.createOptimizedArtifacts("<PlacedObjects>" + baseline + record + "</PlacedObjects>", zones);
        QVERIFY2(artifacts.valid, record.constData());
        QCOMPARE(artifacts.removedDoodadIndices, (QVector<int>{0}));
        QVERIFY2(artifacts.removedUnitIndices.isEmpty(), record.constData());
        QVERIFY2(artifacts.optimizedObjectsBytes.contains(record), record.constData());
    }

    const QByteArray legacyBaseline("ObjectDoodad { Id=1 Type=TreeVisual Position=(5,5,0) }\n");
    const QList<QByteArray> legacyRecords{
        "ObjectDoodad { Id=2 Type=TreeVisual Position=(10,20,0) CustomFootprint=Other }",
        "ObjectDoodad { Id=2 Type=TreeVisual Position=(10,20,0) Variation=1 Variation=2 }",
        "ObjectDoodad { Id=2 Type=TreeVisual Position=(10,20,0) Flag { Index=ForcePlacement Value=1 } }",
        "ObjectDoodad { Id=2 Type=TreeVisual Position=(10,20,0) Pos=(11,21,0) }",
        "ObjectDoodad { Id=2 Type=TreeVisual Position=(10,20,0) garbage }",
        "ObjectUnit { Id=2 UnitType=Marine Player=6 Position=(10,20,0) Player=10 }",
        "ObjectUnit { Id=2 UnitType=Marine Type=Zealot Player=6 Position=(10,20,0) }",
        "ObjectUnit { Id=2 UnitType=Marine Player=6 Position=(10,20,0) AI { Guard=1 } }"};
    for (const auto &record : legacyRecords) {
        const auto artifacts = planner.createOptimizedArtifacts(legacyBaseline + record, zones);
        QVERIFY2(artifacts.valid, record.constData());
        QCOMPARE(artifacts.removedDoodadIndices, (QVector<int>{0}));
        QVERIFY2(artifacts.removedUnitIndices.isEmpty(), record.constData());
        QVERIFY2(artifacts.optimizedObjectsBytes.contains(record), record.constData());
    }
}

void CoreTests::decorationStreamingReadsCompleteNumericValues()
{
    const QByteArray objects(
        "<PlacedObjects>"
        "<ObjectDoodad Id=\"1\" Type=\"TreeVisual\" Position=\"1e1,2e1,-.5\" "
        "Scale=\".5,1.,2e0\" Rotation=\"1e-1\" Pitch=\"-.25\" Roll=\"+2.5e-1\" "
        "Variation=\"6\" TeamColor=\"10\" TintColor=\"255,128,0 1e-1\"/>"
        "<ObjectUnit Id=\"2\" UnitType=\"Marine\" Player=\"10\" Position=\"1.2e1,.5,0e0\" "
        "Scale=\"1.,1e0,1\" Rotation=\"1.5707963267948966e0\"/>"
        "</PlacedObjects>");
    sc2dh::decor::DecorationStreamingPlanner planner;
    const auto parsed = planner.parseObjects(objects);
    QCOMPARE(parsed.size(), 1);
    QVERIFY(parsed[0].dynamicCandidate);
    QCOMPARE(parsed[0].x, 10.0);
    QCOMPARE(parsed[0].y, 20.0);
    QCOMPARE(parsed[0].z, -0.5);
    QCOMPARE(parsed[0].rotation, 0.1);
    QCOMPARE(parsed[0].pitch, -0.25);
    QCOMPARE(parsed[0].roll, 0.25);
    QCOMPARE(parsed[0].scaleX, 0.5);
    QCOMPARE(parsed[0].scaleY, 1.0);
    QCOMPARE(parsed[0].scaleZ, 2.0);
    const auto units = planner.parseUnits(objects);
    QCOMPARE(units.size(), 1);
    QVERIFY(units[0].dynamicCandidate);
    QCOMPARE(units[0].x, 12.0);
    QCOMPARE(units[0].y, 0.5);
    QCOMPARE(units[0].player, 10);
    const QVector<sc2dh::decor::DecorZone> zones{{1, QStringLiteral("Area"), 0, 0, 50, 50}};
    const auto artifacts = planner.createOptimizedArtifacts(objects, zones);
    QVERIFY2(artifacts.valid, qPrintable(artifacts.warnings.join(QStringLiteral("; "))));
    QCOMPARE(artifacts.removedDoodadIndices.size(), 1);
    QCOMPARE(artifacts.removedUnitIndices.size(), 1);
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("DecorOpt_CreateUnit(1, \"Marine\", 0, 10, 12.0, 0.5, \"90.0 1.5707963267948966e0\")")));
    QVERIFY(artifacts.galaxySource.contains(QStringLiteral("Color(100.0, 50.196078, 0.0), 0.1, 0.0")));
}

void CoreTests::decorationStreamingInjectsGalaxyIncludeOnce()
{
    const QByteArray mapScript = QByteArrayLiteral(
        "include \"TriggerLibs/NativeLib\"\n"
        "\n"
        "void InitMap() {\n"
        "}\n");
    sc2dh::decor::DecorationStreamingPlanner planner;
    QByteArray rewritten;
    QString error;
    QVERIFY2(planner.injectGalaxyInclude(mapScript,
                                         QStringLiteral("scripts/sc2dh_decor_opt.galaxy"),
                                         &rewritten,
                                         &error),
             qPrintable(error));
    QString text = QString::fromUtf8(rewritten);
    QVERIFY(text.startsWith(QStringLiteral("include \"scripts/sc2dh_decor_opt\"")));
    QCOMPARE(text.count(QStringLiteral("include \"scripts/sc2dh_decor_opt\"")), 1);
    QVERIFY(!text.contains(QStringLiteral("sc2dh_decor_opt.galaxy.galaxy")));
    QCOMPARE(text.count(QStringLiteral("DecorOpt_Init();")), 1);
    QVERIFY(text.contains(QStringLiteral("include \"TriggerLibs/NativeLib\"")));
    QVERIFY(!text.contains(QStringLiteral("DecorOpt_CreateZone(1);")));
    QVERIFY(!text.contains(QStringLiteral("NAME_OUT_FUNK_1();")));

    QByteArray twice;
    QVERIFY2(planner.injectGalaxyInclude(rewritten,
                                         QStringLiteral("scripts/sc2dh_decor_opt.galaxy"),
                                         &twice,
                                         &error),
             qPrintable(error));
    text = QString::fromUtf8(twice);
    QCOMPARE(text.count(QStringLiteral("include \"scripts/sc2dh_decor_opt\"")), 1);
    QCOMPARE(text.count(QStringLiteral("DecorOpt_Init();")), 1);

    QVERIFY(!planner.injectGalaxyInclude(mapScript, QStringLiteral("scripts/not_galaxy.txt"), &rewritten, &error));
    QVERIFY(!planner.injectGalaxyInclude(QByteArrayLiteral("include \"TriggerLibs/NativeLib\"\n"),
                                         QStringLiteral("scripts/sc2dh_decor_opt.galaxy"),
                                         &rewritten,
                                         &error));
    QVERIFY(error.contains(QStringLiteral("InitMap")));

    QVERIFY(!planner.injectGalaxyInclude(QByteArrayLiteral(
                                                 "void DecorOpt_Init() {}\n"
                                                 "void InitMap() {}\n"),
                                             QStringLiteral("scripts/sc2dh_decor_opt.galaxy"),
                                             &rewritten,
                                             &error));
    QVERIFY(error.contains(QStringLiteral("already defines DecorOpt_Init")));
    QVERIFY(!planner.injectGalaxyInclude(QByteArrayLiteral(
                                                 "void InitMap() { DecorOpt_Init(); }\n"),
                                             QStringLiteral("scripts/sc2dh_decor_opt.galaxy"),
                                             &rewritten,
                                             &error));
    QVERIFY(error.contains(QStringLiteral("already references DecorOpt_Init")));
    QVERIFY2(planner.injectGalaxyInclude(QByteArrayLiteral(
                                          "// DecorOpt_Init() is documented here only.\n"
                                          "void InitMap() {}\n"),
                                      QStringLiteral("scripts/sc2dh_decor_opt.galaxy"),
                                      &rewritten,
                                      &error),
             qPrintable(error));
    QVERIFY(QString::fromUtf8(rewritten).contains(QStringLiteral("DecorOpt_Init();")));
}

void CoreTests::decorationStreamingPreparesArchivePatch()
{
    const QByteArray objects = QByteArrayLiteral(
        "ObjectDoodad { Id = 21 Name = \"VisualA\" Type = \"TreeVisual\" Position = (10, 10, 0) }\n"
        "ObjectDoodad { Id = 22 Name = \"StaticBlock\" Type = \"PathingBlocker\" Position = (11, 11, 0) Flags = \"Pathing\" }\n");
    const QByteArray mapScript = QByteArrayLiteral(
        "include \"TriggerLibs/NativeLib\"\n"
        "void InitMap() {\n"
        "}\n");
    const QVector<sc2dh::decor::DecorZone> zones = {
        {1, QStringLiteral("ZoneA"), 0.0, 0.0, 50.0, 50.0}
    };

    const sc2dh::decor::DecorationArchivePatch patch =
        sc2dh::decor::DecorationStreamingPlanner().prepareArchivePatch(objects, mapScript, zones);

    QVERIFY2(patch.valid, qPrintable(patch.error + QStringLiteral(" ") + patch.warnings.join(QStringLiteral("; "))));
    QVERIFY(patch.replacementEntries.contains(QStringLiteral("Objects")));
    QVERIFY(patch.replacementEntries.contains(QStringLiteral("MapScript.galaxy")));
    QVERIFY(patch.replacementEntries.contains(QStringLiteral("scripts/sc2dh_decor_opt.galaxy")));

    const QString optimizedObjects = QString::fromUtf8(patch.replacementEntries.value(QStringLiteral("Objects")));
    QVERIFY(!optimizedObjects.contains(QStringLiteral("VisualA")));
    QVERIFY(optimizedObjects.contains(QStringLiteral("StaticBlock")));

    const QString rewrittenMapScript = QString::fromUtf8(patch.replacementEntries.value(QStringLiteral("MapScript.galaxy")));
    QCOMPARE(rewrittenMapScript.count(QStringLiteral("include \"scripts/sc2dh_decor_opt\"")), 1);
    QCOMPARE(rewrittenMapScript.count(QStringLiteral("DecorOpt_Init();")), 1);
    QVERIFY(rewrittenMapScript.contains(QStringLiteral("include \"TriggerLibs/NativeLib\"")));

    const QString runtime = QString::fromUtf8(patch.replacementEntries.value(QStringLiteral("scripts/sc2dh_decor_opt.galaxy")));
    QVERIFY(runtime.contains(QStringLiteral("void Create_Game_area_1()")));
    QVERIFY(runtime.contains(QStringLiteral("VisualA")) || runtime.contains(QStringLiteral("TreeVisual")));
    QVERIFY(!runtime.contains(QStringLiteral("StaticBlock")));
}

void CoreTests::decorationVisibilityStreamingPreservesObjectsAndGeneratesRestoreApi()
{
    const QByteArray objects = QByteArrayLiteral(
        "<PlacedObjects Version=\"27\">\n"
        "  <ObjectDoodad Id=\"101\" Variation=\"3\" Position=\"10,10,8\" Rotation=\"1\" Scale=\"1,1,1\" Type=\"RaisedVisual\">"
        "<Flag Index=\"HeightAbsolute\" Value=\"1\"/></ObjectDoodad>\n"
        "  <ObjectDoodad Id=\"102\" Position=\"11,10,0\" Type=\"PathingBlocker\"/>\n"
        "  <ObjectDoodad Id=\"103\" Name=\"ScriptedVisual\" Position=\"12,10,0\" Type=\"TreeVisual\"/>\n"
        "  <ObjectDoodad Id=\"104\" Position=\"0,10,0\" Type=\"BoundaryVisual\"/>\n"
        "</PlacedObjects>\n");
    const QByteArray mapScript = QByteArrayLiteral(
        "include \"TriggerLibs/NativeLib\"\n"
        "void InitMap() {\n}\n");
    const QVector<sc2dh::decor::DecorZone> zones = {
        {1, QStringLiteral("Visibility Zone"), 0.0, 0.0, 50.0, 50.0}
    };
    sc2dh::decor::DecorationSafetyContext safety;
    safety.referenceFilesByDoodadKey.insert(QStringLiteral("scriptedvisual"),
                                            {QStringLiteral("MapScript.galaxy")});
    sc2dh::decor::GalaxyGenerationOptions options;
    options.functionPrefix = QStringLiteral("KSPDecor");
    options.batchLimit = 8;

    sc2dh::decor::DecorationStreamingPlanner planner;
    const sc2dh::decor::DecorationVisibilityArtifacts artifacts =
        planner.createVisibilityArtifacts(objects, zones, safety, options);

    QVERIFY2(artifacts.valid, qPrintable(artifacts.warnings.join(QStringLiteral("; "))));
    QVERIFY(artifacts.objectsPreserved);
    QCOMPARE(artifacts.controlledDoodadIndices, QVector<int>{0});
    QVERIFY(artifacts.plan.doodads.at(0).visibilityCandidate);
    QVERIFY(artifacts.plan.doodads.at(0).dynamicCandidate);
    QVERIFY(artifacts.plan.doodads.at(2).visibilityStaticOnlyReason.contains(QStringLiteral("referenced by trigger/script")));
    QCOMPARE(artifacts.plan.boundaryDoodads, QVector<int>{3});

    const QString runtime = artifacts.galaxySource;
    QVERIFY(runtime.contains(QStringLiteral("DoodadFromId(101)")));
    QVERIFY(runtime.contains(QStringLiteral("SetVisibility 0")));
    QVERIFY(runtime.contains(QStringLiteral("SetVisibility 1")));
    QVERIFY(runtime.contains(QStringLiteral("void DecorOpt_HideZone(int zoneId)")));
    QVERIFY(runtime.contains(QStringLiteral("void DecorOpt_RestoreZone(int zoneId)")));
    QVERIFY(runtime.contains(QStringLiteral("void KSPDecor_Hide_1()")));
    QVERIFY(runtime.contains(QStringLiteral("void KSPDecor_Restore_1()")));
    QVERIFY(!runtime.contains(QStringLiteral("DoodadFromId(102)")));
    QVERIFY(!runtime.contains(QStringLiteral("DoodadFromId(103)")));
    QVERIFY(!runtime.contains(QStringLiteral("\"Destroy\"")));
    QStringList runtimeErrors;
    QVERIFY2(planner.validateGeneratedVisibilityGalaxy(runtime, &runtimeErrors),
             qPrintable(runtimeErrors.join(QStringLiteral("; "))));

    const sc2dh::decor::DecorationArchivePatch patch =
        planner.prepareVisibilityArchivePatch(objects, mapScript, zones, safety, options);
    QVERIFY2(patch.valid, qPrintable(patch.error + QStringLiteral(" ") + patch.warnings.join(QStringLiteral("; "))));
    QCOMPARE(patch.mode, sc2dh::decor::DecorationOptimizationMode::VisibilityOnly);
    QVERIFY(!patch.replacementEntries.contains(QStringLiteral("Objects")));
    QVERIFY(patch.replacementEntries.contains(QStringLiteral("MapScript.galaxy")));
    QVERIFY(patch.replacementEntries.contains(QStringLiteral("scripts/sc2dh_decor_opt.galaxy")));
    const QString rewrittenMapScript = QString::fromUtf8(patch.replacementEntries.value(QStringLiteral("MapScript.galaxy")));
    QCOMPARE(rewrittenMapScript.count(QStringLiteral("DecorOpt_Init();")), 1);
}

void CoreTests::decorationMapCopyKeepsSurfacesAndTypeReferencedDoodads()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive writer is unavailable.");
#else
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString source = QDir(dir.path()).filePath(QStringLiteral("SurfaceSource.SC2Map"));
    const QString output = QDir(dir.path()).filePath(QStringLiteral("SurfaceOutput.SC2Map"));
    const QByteArray objects = QByteArrayLiteral(
        "<PlacedObjects>\n"
        "<ObjectDoodad Id=\"101\" Type=\"IceCliff\" Position=\"10,10,0\"/>\n"
        "<ObjectDoodad Id=\"102\" Type=\"Aiur_City_Platform\" Position=\"11,10,0\"/>\n"
        "<ObjectDoodad Id=\"103\" Type=\"CustomSurface\" Position=\"12,10,0\"/>\n"
        "<ObjectDoodad Id=\"104\" Type=\"CinematicWalls\" Position=\"13,10,0\"/>\n"
        "<ObjectDoodad Id=\"105\" Type=\"CinematicWalls\" Position=\"14,10,0\"/>\n"
        "<ObjectDoodad Id=\"106\" Type=\"FreeTree\" Position=\"15,10,0\"/>\n"
        "<ObjectDoodad Id=\"107\" Type=\"SpacePlatform_Lantern_White\" Position=\"16,10,0\"/>\n"
        "<ObjectUnit Id=\"108\" UnitType=\"Marine\" Player=\"1\" Position=\"17,10,0\"/>\n"
        "<ObjectUnit Id=\"109\" UnitType=\"ProtossBridge\" Player=\"0\" Position=\"18,10,0\"/>\n"
        "<ObjectDoodad Id=\"110\" Type=\"ActorRegionWall\" Position=\"19,10,0\" Rotation=\"6.2541\" Pitch=\"5.672\" Scale=\"5,5,5\" Variation=\"6\"/>\n"
        "</PlacedObjects>\n");
    QString error;
    QVERIFY2(createTestMpqArchive(source, {
        {QStringLiteral("Objects"), objects},
        {QStringLiteral("MapScript.galaxy"), QByteArrayLiteral(
            "include \"TriggerLibs/NativeLib\"\n"
            "// PlayAnimationOnDoodadsInRegion(RegionEntireMap(), \"FreeTree\");\n"
            "void InitMap() { UnknownPlacementLookup(\"CinematicWalls\"); libNtve_gf_PlayAnimationOnDoodadsInRegion(RegionEntireMap(), \"CinematicWalls\", c_animNameDefault, \"Spell\", 0, 1.0); UnitGroup(\"Marine\", 1, RegionEntireMap(), null, 0);\n"
            "libNtve_gf_PlayAnimationOnDoodadsInRegion(RegionFromId(15), \"ActorRegionWall\", c_animNameDefault, \"Spell IGNORE Cinematic\", 0, 10.0);\n"
            "libNtve_gf_ShowHideDoodadsInRegion(true, RegionFromId(15), \"ActorRegionWall\");\n"
            "libVCMI_gf_SendActorMessageToDoodadsInRegion(\"SetTintColor 255,255,255 1.0\", \"ActorRegionWall\", RegionFromId(15)); }\n")},
        {QStringLiteral("Base.SC2Data/GameData/ActorData.xml"), QByteArrayLiteral(
            "<Catalog><CActorDoodad id=\"CustomSurface\"><EditorCategories value=\"DoodadType:TerrainObject\"/><Footprint value=\"PhysicalSurface\"/></CActorDoodad></Catalog>")}
    }, &error), qPrintable(error));
    sc2dh::decor::DecorOptimizedMapRequest request;
    request.sourceArchivePath = source;
    request.outputArchivePath = output;
    request.writeRestoreSidecars = true;
    request.safetyContext.keepReferencedTypes = true;
    request.zones = {{1, QStringLiteral("Map"), 0, 0, 50, 50}};
    const auto result = sc2dh::decor::DecorationMapCopyService().createOptimizedCopy(request);
    QVERIFY2(result.success, qPrintable(result.error));
    QCOMPARE(result.removedDoodads, 4);
    QCOMPARE(result.removedUnits, 1); // Marine is queried by type; the bridge-shaped unit remains eligible.
    Sc2Archive archive;
    QVERIFY2(archive.load(output, &error), qPrintable(error));
    QByteArray kept;
    QByteArray runtime;
    QVERIFY(archive.readEntry(QStringLiteral("Objects"), &kept, &error));
    QVERIFY(archive.readEntry(QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), &runtime, &error));
    for (const char *type : {"CustomSurface", "CinematicWalls", "Marine", "ActorRegionWall"}) {
        QVERIFY(kept.contains(type));
        QVERIFY(!runtime.contains(type));
    }
    QVERIFY(!kept.contains("FreeTree"));
    QVERIFY(runtime.contains("FreeTree"));
    QVERIFY(runtime.contains("SpacePlatform_Lantern_White"));
    QVERIFY(kept.contains("ActorRegionWall"));
    QVERIFY(!runtime.contains("\"ActorRegionWall\""));
    QVERIFY(runtime.contains("DecorOpt_SetTransform(a, transform);"));
    for (const char *type : {"IceCliff", "Aiur_City_Platform", "ProtossBridge"}) {
        QVERIFY(!kept.contains(type));
        QVERIFY(runtime.contains(type));
    }
    const QString restored = QDir(dir.path()).filePath(QStringLiteral("SurfaceRestored.SC2Map"));
    const auto restore = sc2dh::decor::DecorationMapCopyService().restoreOptimizedCopy({output, restored});
    QVERIFY2(restore.success, qPrintable(restore.error));
    Sc2Archive restoredArchive;
    QVERIFY(restoredArchive.load(restored, &error));
    QVERIFY(restoredArchive.readEntry(QStringLiteral("Objects"), &kept, &error));
    QCOMPARE(kept, objects);
    request.mode = sc2dh::decor::DecorationOptimizationMode::VisibilityOnly;
    request.dryRun = true;
    request.outputArchivePath = QDir(dir.path()).filePath(QStringLiteral("SurfaceVisibility.SC2Map"));
    const auto visibility = sc2dh::decor::DecorationMapCopyService().createOptimizedCopy(request);
    QVERIFY2(visibility.success, qPrintable(visibility.error));
    QCOMPARE(visibility.visibilityControlledDoodads, 4);
    QVERIFY(!QFileInfo::exists(request.outputArchivePath));
#endif
}

void CoreTests::decorationMapCopyKeepsTriggerReferencedUnitTypes()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive writer is unavailable.");
#else
    const QByteArray objects = QByteArrayLiteral(
        "<PlacedObjects>"
        "<ObjectUnit Id=\"601\" UnitType=\"CommandCenter\" Player=\"1\" Position=\"10,10,0\"/>"
        "<ObjectUnit Id=\"602\" UnitType=\"CommandCenter\" Player=\"6\" Position=\"20,20,0\"/>"
        "<ObjectUnit Id=\"603\" UnitType=\"Marine\" Player=\"10\" Position=\"30,30,0\"/>"
        "<ObjectDoodad Id=\"604\" Type=\"FreeTree\" Position=\"35,35,0\"/>"
        "<ObjectDoodad Id=\"605\" Type=\"ReferencedDecor\" Position=\"40,40,0\"/>"
        "</PlacedObjects>");
    const QVector<QPair<QString, QByteArray>> references = {
        {QStringLiteral("scripts/spawn.galaxy"), QByteArrayLiteral(
            "// UnitGroup(\"Marine\", 1, RegionEntireMap(), null, 0);\n"
            "/* const string example = \"Marine\"; */\n"
            "void SpawnHero() { unit cc = UnitGroupUnit(UnitGroup(\"CommandCenter\", 1, RegionEntireMap(), null, 0), 1);"
            " UnitCreate(1, \"Hero\", 0, 1, UnitGetPosition(cc), 0); Lookup(\"MarineOther\");"
            " FindType(\"Command\" + \"Center\"); HideDecor(\"ReferencedDecor\"); }\n"
            "// Lookup(\"FreeTree\");")},
        {QStringLiteral("Triggers"), QByteArrayLiteral(
            "<TriggerData><Element Type=\"Param\" Id=\"CCType\"><Value>CommandCenter</Value>"
            "<ValueType Type=\"gamelink\"/><ValueGameType Type=\"Unit\"/></Element>"
            "<Element Type=\"Param\" Id=\"DecorType\"><Value>ReferencedDecor</Value><ValueGameType Type=\"Actor\"/></Element>"
            "<!-- <Value>Marine</Value><Value>FreeTree</Value> --><Element Type=\"Comment\"><Value>Marine</Value><Value>FreeTree</Value></Element></TriggerData>")},
        {QStringLiteral("TriggerLibs/Spawn.SC2Lib"), QByteArrayLiteral(
            "<TriggerData><Library Id=\"Spawn\"><Element Type=\"FunctionDef\">"
            "<ScriptCode><![CDATA[// Lookup(\"Marine\");\n"
            "FindSpawnAnchor(\"CommandCenter\"); HideDecor(\"Referenced\" + \"Decor\");"
            "// Lookup(\"FreeTree\");\n]]></ScriptCode></Element></Library></TriggerData>")}
    };
    for (const auto &reference : references) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString source = QDir(dir.path()).filePath(QStringLiteral("Source.SC2Map"));
        const QString output = QDir(dir.path()).filePath(QStringLiteral("Output.SC2Map"));
        QString error;
        QVERIFY2(createTestMpqArchive(source, {
            {QStringLiteral("Objects"), objects},
            {QStringLiteral("MapScript.galaxy"), QByteArrayLiteral("void InitMap() {}")},
            {reference.first, reference.second},
            {QStringLiteral("Base.SC2Data/GameData/UnitData.xml"), QByteArrayLiteral("<Catalog><CUnit id=\"Marine\"/></Catalog>")},
            {QStringLiteral("Preload.xml"), QByteArrayLiteral("<Preload><Unit id=\"Marine\"/></Preload>")},
            {QStringLiteral("enUS.SC2Data/LocalizedData/GameStrings.txt"), QByteArrayLiteral("Unit/Name/Marine=Marine\n")}
        }, &error), qPrintable(error));
        sc2dh::decor::DecorOptimizedMapRequest request;
        request.sourceArchivePath = source;
        request.outputArchivePath = output;
        request.zones = {{1, QStringLiteral("Map"), 0, 0, 50, 50}};
        request.safetyContext.keepReferencedTypes = true;
        sc2dh::decor::DecorationMapCopyService service;
        const auto safety = service.inspectSafety(request, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const auto files = safety.referenceFilesByUnitType.value(QStringLiteral("commandcenter"));
        QCOMPARE(files.size(), 1);
        QCOMPARE(QString(files.first()).replace(QLatin1Char('\\'), QLatin1Char('/')), reference.first);
        QVERIFY(!safety.referenceFilesByUnitType.contains(QStringLiteral("marine")));
        QVERIFY(safety.referenceFilesByDoodadType.contains(QStringLiteral("referenceddecor")));
        QVERIFY(!safety.referenceFilesByDoodadType.contains(QStringLiteral("freetree")));
        const auto result = service.createOptimizedCopy(request);
        QVERIFY2(result.success, qPrintable(result.error));
        QCOMPARE(result.removedUnits, 1);
        QCOMPARE(result.removedDoodads, 1);
        QCOMPARE(result.patch.artifacts.plan.staticOnlyUnits.size(), 2);
        for (int index : result.patch.artifacts.plan.staticOnlyUnits) {
            const auto &unit = result.patch.artifacts.plan.units[index];
            QCOMPARE(unit.type, QStringLiteral("CommandCenter"));
            QVERIFY(QString(unit.staticOnlyReason).replace(QLatin1Char('\\'), QLatin1Char('/')).contains(reference.first));
        }
        Sc2Archive archive;
        QVERIFY(archive.load(output, &error));
        QByteArray kept, runtime;
        QVERIFY(archive.readEntry(QStringLiteral("Objects"), &kept, &error));
        QVERIFY(archive.readEntry(QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), &runtime, &error));
        QCOMPARE(kept.count("UnitType=\"CommandCenter\""), 2);
        QVERIFY(!kept.contains("UnitType=\"Marine\""));
        QVERIFY(!runtime.contains("\"CommandCenter\""));
        QVERIFY(runtime.contains("\"Marine\""));
        QVERIFY(kept.contains("Type=\"ReferencedDecor\""));
        QVERIFY(!runtime.contains("\"ReferencedDecor\""));
        QVERIFY(!kept.contains("Type=\"FreeTree\""));
        QVERIFY(runtime.contains("\"FreeTree\""));
        const QString restored = QDir(dir.path()).filePath(QStringLiteral("Restored.SC2Map"));
        const auto restore = service.restoreGalaxyCopy({output, restored});
        QVERIFY2(restore.success, qPrintable(restore.error));
        QCOMPARE(restore.restoredUnits, 1);
        QCOMPARE(restore.restoredDoodads, 1);
        QVERIFY(archive.load(restored, &error));
        QVERIFY(archive.readEntry(QStringLiteral("Objects"), &kept, &error));
        QCOMPARE(kept.count("UnitType=\"CommandCenter\""), 2);
        QCOMPARE(kept.count("UnitType=\"Marine\""), 1);
    }
#endif
}

void CoreTests::decorationGuiActionBuildsEditableSwitchAndIncludes()
{
    using namespace sc2dh::decor;
    DecorationStreamingPlan plan;
    plan.zones = {{35, {}, {}, QStringLiteral("Map_1_Doodads")},
                  {36, {}, {}, QStringLiteral("Map_2_Doodads")},
                  {8, {}, {}, QStringLiteral("Map_3")}};
    GalaxyGenerationOptions options;
    options.useRegionNames = true;
    options.publicFunctionNames = {{35, QStringLiteral("Map_1")}, {36, QStringLiteral("Map_2")}, {8, QStringLiteral("Map_3")}};
    const QByteArray triggers = QByteArrayLiteral(
        "<TriggerData><Root><Item Type=\"CustomScript\" Id=\"A001\"/><Item Type=\"Trigger\" Id=\"A002\"/></Root>"
        "<Element Type=\"CustomScript\" Id=\"A001\"><ScriptCode>include \"scripts/sc2dh_decor_opt.galaxy\"</ScriptCode></Element>"
        "<Element Type=\"Trigger\" Id=\"A002\"><Action Type=\"FunctionCall\" Id=\"A003\"/><Action Type=\"FunctionCall\" Id=\"A004\"/></Element>"
        "<Element Type=\"FunctionCall\" Id=\"A003\"><FunctionDef Type=\"FunctionDef\" Library=\"Ntve\" Id=\"00000123\"/><ScriptCode>Create_Map_1();</ScriptCode></Element>"
        "<Element Type=\"FunctionCall\" Id=\"A004\"><FunctionDef Type=\"FunctionDef\" Library=\"Ntve\" Id=\"00000123\"/><SubFunctionType Type=\"SubFuncType\" Library=\"Ntve\" Id=\"363CE97C\"/><ScriptCode>Create_Map_2();</ScriptCode></Element>"
        "</TriggerData>");
    const QByteArray script = QByteArrayLiteral(
        "include \"TriggerLibs/NativeLib\"\ninclude \"scripts/sc2dh_decor_opt.galaxy\"\n"
        "void Create_Map_1();\n// Create_Map_2();\n"
        "void InitMap() { Create_Map_1(); Create_Map_3(); string example = \"Create_Map_2();\"; }\n");
    DecorGuiActionOptions gui;
    gui.enabled = true;
    gui.actionName = QStringLiteral("My map loader");
    gui.presetName = QStringLiteral("My areas");
    const auto result = buildDecorGuiAction(triggers, script, QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), plan, options, gui);
    QVERIFY2(result.valid, qPrintable(result.error));
    QCOMPARE(result.convertedCalls, 2);
    QCOMPARE(result.mapScript.count("include \"scripts/sc2dh_decor_opt\""), 1);
    QVERIFY(!result.mapScript.contains("include \"scripts/sc2dh_decor_opt.galaxy\""));
    QVERIFY(result.mapScript.contains("void Create_Map_1();")); // Forward declarations are not rewritten as action calls.
    QVERIFY(result.mapScript.contains("// Create_Map_2();"));
    QVERIFY(result.mapScript.contains("\"Create_Map_2();\""));
    pugi::xml_document doc;
    QVERIFY(doc.load_buffer(result.triggers.constData(), size_t(result.triggers.size())));
    auto root = doc.child("TriggerData");
    const auto firstItem = root.child("Root").child("Item");
    QCOMPARE(QString::fromUtf8(firstItem.attribute("Type").value()), QStringLiteral("Category"));
    QSet<QString> ids;
    pugi::xml_node function, preset, switchCall;
    int cases = 0, customIncludes = 0;
    QSet<QString> editableCalls;
    for (auto e : root.children("Element")) {
        const QString id = QString::fromUtf8(e.attribute("Id").value());
        QVERIFY2(!ids.contains(id), qPrintable(id));
        ids.insert(id);
        const QString type = QString::fromUtf8(e.attribute("Type").value());
        if (type == QStringLiteral("Preset")) preset = e;
        if (type == QStringLiteral("FunctionDef")) function = e;
        if (type == QStringLiteral("CustomScript")) ++customIncludes;
        const QString nativeId = QString::fromUtf8(e.child("FunctionDef").attribute("Id").value());
        if (nativeId == QStringLiteral("91C49196")) switchCall = e;
        if (nativeId == QStringLiteral("3A1227AB")) ++cases;
        if (nativeId == QStringLiteral("00000123")) {
            // ScriptCode follows the native multi-line XML framing contract.
            // Keep the action body between the native opening/closing lines.
            auto lines = QString::fromUtf8(e.child("ScriptCode").text().get()).split(QLatin1Char('\n'));
            QVERIFY(lines.size() >= 3);
            QVERIFY(lines.first().trimmed().isEmpty());
            QVERIFY(lines.last().trimmed().isEmpty());
            lines.removeFirst(); lines.removeLast();
            editableCalls.insert(lines.join(QLatin1Char('\n')).trimmed());
        }
        if (id == QStringLiteral("A004")) {
            QVERIFY(!e.child("ScriptCode"));
            QCOMPARE(QString::fromUtf8(e.child("SubFunctionType").attribute("Id").value()), QStringLiteral("363CE97C"));
        }
    }
    QVERIFY(function.child("FlagAction"));
    QCOMPARE(QString::fromUtf8(function.child("Label").attribute("Library").value()), QStringLiteral("Ntve"));
    QCOMPARE(QString::fromUtf8(function.child("Label").attribute("Id").value()), QStringLiteral("1C34099B")); // Environment
    QVERIFY(preset.child("PresetInteger"));
    QCOMPARE(int(std::distance(preset.children("Item").begin(), preset.children("Item").end())), 3);
    QVERIFY(switchCall);
    QCOMPARE(cases, 3);
    QCOMPARE(editableCalls, (QSet<QString>{QStringLiteral("Create_Map_1();"), QStringLiteral("Create_Map_2();"), QStringLiteral("Create_Map_3();")}));
    QCOMPARE(customIncludes, 1);
    QVERIFY(result.triggerStrings.values().contains(QStringLiteral("My map loader")));
    QVERIFY(result.triggerStrings.values().contains(QStringLiteral("My areas")));
    for (const auto &zone : plan.zones) QVERIFY(result.triggerStrings.values().contains(zone.zoneName));
    // Every local reference resolves to exactly one generated or preserved element.
    QVector<pugi::xml_node> pending{root};
    while (!pending.isEmpty()) {
        const auto e = pending.takeLast();
        if (e.attribute("Id") && !e.attribute("Library") && QString::fromUtf8(e.name()) != QStringLiteral("Element"))
            QVERIFY(ids.contains(QString::fromUtf8(e.attribute("Id").value())));
        for (auto child : e.children()) if (child.type() == pugi::node_element) pending << child;
    }
    const auto missing = buildDecorGuiAction({}, QByteArrayLiteral("include \"TriggerLibs/NativeLib\"\nvoid InitMap() {}"),
                                           QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), plan, options, gui);
    QVERIFY2(missing.valid, qPrintable(missing.error));
    QVERIFY(missing.triggers.contains("include &quot;scripts/sc2dh_decor_opt&quot;")
            || missing.triggers.contains("include \"scripts/sc2dh_decor_opt\""));
    QCOMPARE(missing.mapScript.count("include \"scripts/sc2dh_decor_opt\""), 1);
    const auto onlyGalaxy = buildDecorGuiAction({}, script, QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), plan, options, gui);
    QVERIFY2(onlyGalaxy.valid, qPrintable(onlyGalaxy.error));
    QVERIFY(onlyGalaxy.triggers.contains("scripts/sc2dh_decor_opt"));
    QCOMPARE(onlyGalaxy.mapScript.count("include \"scripts/sc2dh_decor_opt\""), 1);
    QVERIFY(!buildDecorGuiAction(QByteArrayLiteral("<broken>"), script, QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), plan, options, gui).valid);
    QVERIFY(!buildDecorGuiAction(result.triggers, result.mapScript, QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), plan, options, gui).valid);
}

void CoreTests::decorationGuiActionMapCopyAndRestore()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive writer is unavailable.");
#else
    using namespace sc2dh::decor;
    const QByteArray objects = QByteArrayLiteral("<PlacedObjects><ObjectDoodad Id=\"101\" Type=\"FreeTree\" Position=\"10,10,0\"/></PlacedObjects>");
    const QByteArray triggers = QByteArrayLiteral("<TriggerData><Root><Item Type=\"FunctionCall\" Id=\"A001\"/></Root><Element Type=\"FunctionCall\" Id=\"A001\"><FunctionDef Type=\"FunctionDef\" Library=\"Ntve\" Id=\"00000123\"/><ScriptCode>Create_Map_1();</ScriptCode></Element></TriggerData>");
    const QByteArray mapScript = QByteArrayLiteral("include \"TriggerLibs/NativeLib\"\nvoid InitMap() { Create_Map_1(); }");
    const QByteArray strings = QByteArrayLiteral("Existing/Name=Keep me\n");
    for (bool backup : {false, true}) {
        QTemporaryDir dir;
        const QString source = QDir(dir.path()).filePath(QStringLiteral("Source.SC2Map"));
        const QString output = QDir(dir.path()).filePath(QStringLiteral("Gui.SC2Map"));
        QString error;
        QVERIFY2(createTestMpqArchive(source, {{QStringLiteral("Objects"), objects}, {QStringLiteral("MapScript.galaxy"), mapScript},
            {QStringLiteral("Triggers"), triggers}, {QStringLiteral("enUS.SC2Data/LocalizedData/TriggerStrings.txt"), strings},
            {QStringLiteral("ruRU.SC2Data/LocalizedData/TriggerStrings.txt"), strings}}, &error), qPrintable(error));
        DecorOptimizedMapRequest request;
        request.sourceArchivePath = source;
        request.outputArchivePath = output;
        request.zones = {{35, QStringLiteral("Map_1_Doodads"), 0, 0, 50, 50}, {8, QStringLiteral("Map_3"), 0, 0, 60, 60}};
        request.galaxyOptions.useRegionNames = true;
        request.galaxyOptions.publicFunctionNames = {{35, QStringLiteral("Map_1")}, {8, QStringLiteral("Map_3")}};
        request.galaxyOptions.entireMapEntryZoneId = 8;
        request.guiAction.enabled = true;
        request.writeRestoreSidecars = backup;
        DecorationMapCopyService service;
        const auto result = service.createOptimizedCopy(request);
        QVERIFY2(result.success, qPrintable(result.error));
        QVERIFY(result.sourceUnchanged);
        Sc2Archive archive;
        QVERIFY(archive.load(output, &error));
        QByteArray guiTriggers, guiScript, runtime, localized;
        QVERIFY(archive.readEntry(QStringLiteral("Triggers"), &guiTriggers, &error));
        QVERIFY(archive.readEntry(QStringLiteral("MapScript.galaxy"), &guiScript, &error));
        QVERIFY(archive.readEntry(QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), &runtime, &error));
        QVERIFY(runtime.contains("void Create_Map_1()"));
        QVERIFY(runtime.contains("void Create_Map_3()"));
        QVERIFY(guiScript.contains("gf_SC2DH_MapEnvironment_"));
        for (const QString &locale : {QStringLiteral("enUS"), QStringLiteral("ruRU")}) {
            QVERIFY(archive.readEntry(locale + QStringLiteral(".SC2Data/LocalizedData/TriggerStrings.txt"), &localized, &error));
            QVERIFY(localized.startsWith(strings));
            QVERIFY(localized.contains("Create Map Environment From Galaxy"));
            QVERIFY(localized.contains("Galaxy Map Region"));
            QVERIFY(localized.contains("Map_1_Doodads"));
        }
        const QString restored = QDir(dir.path()).filePath(QStringLiteral("Restored.SC2Map"));
        const auto restore = service.restoreGalaxyCopy({output, restored});
        QVERIFY2(restore.success, qPrintable(restore.error));
        QCOMPARE(restore.restoredDoodads, 1);
        QVERIFY(archive.load(restored, &error));
        QByteArray actual;
        QVERIFY(archive.readEntry(QStringLiteral("Triggers"), &actual, &error));
        QCOMPARE(actual, guiTriggers); // Editable GUI actions still call the restored runtime stubs.
        if (backup) {
            const QString exact = QDir(dir.path()).filePath(QStringLiteral("Exact.SC2Map"));
            const auto rollback = service.restoreOptimizedCopy({output, exact});
            QVERIFY2(rollback.success, qPrintable(rollback.error));
            QVERIFY(archive.load(exact, &error));
            QVERIFY(archive.readEntry(QStringLiteral("Triggers"), &actual, &error));
            QCOMPARE(actual, triggers);
            QVERIFY(archive.readEntry(QStringLiteral("enUS.SC2Data/LocalizedData/TriggerStrings.txt"), &actual, &error));
            QCOMPARE(actual, strings);
            QVERIFY(archive.readEntry(QStringLiteral("MapScript.galaxy"), &actual, &error));
            QCOMPARE(actual, mapScript);
        }
    }
#endif
}

void CoreTests::decorationStreamingExtendedUnitsAndWholeMapFallback()
{
    using namespace sc2dh::decor;
    const QByteArray source = QByteArrayLiteral(
        "<PlacedObjects>"
        "<ObjectDoodad Id=\"1\" Type=\"TerrainObjectStarshipFloraPodDoodadD\" Position=\"90,90,2\"><Flag Index=\"NoDoodadFootprint\" Value=\"1\"/></ObjectDoodad>"
        "<ObjectDoodad Id=\"2\" Type=\"Tree\" Position=\"15,15,0\"/>"
        "<ObjectUnit Id=\"11\" UnitType=\"Marine\" Player=\"1\" Position=\"10,10,0\" Scale=\"1.25,1.5,2\"/>"
        "<ObjectUnit Id=\"12\" UnitType=\"PurifierMineralField\" Position=\"80,80,-0.0063\" Scale=\"1,1,1\" Variation=\"6\" Resources=\"3200\"><Flag Index=\"HeightOffset\" Value=\"1\"/></ObjectUnit>"
        "<ObjectUnit Id=\"13\" UnitType=\"Factory\" Player=\"5\" Position=\"15,15,0\"><Flag Index=\"UnitNoCreate\" Value=\"1\"/><Flag Index=\"UnitHidden\" Value=\"1\"/><Flag Index=\"DeferModelLoad\" Value=\"1\"/><AIFlag Index=\"IsUseable\" Value=\"0\"/></ObjectUnit>"
        "<ObjectUnit Id=\"14\" UnitType=\"CommandCenter\" Player=\"1\" Position=\"18,18,0\"/>"
        "<ObjectUnit Id=\"15\" UnitType=\"Stalker\" Player=\"6\" Position=\"10,10,0\"/>"
        "<ObjectUnit Id=\"16\" UnitType=\"Marine\" Player=\"1\" Position=\"11,11,0\"/>"
        "<ObjectUnit Id=\"17\" UnitType=\"Civilian\" Player=\"11\" Position=\"12,12,0\" Variation=\"1\"><Flag Index=\"UnitHidden\" Value=\"1\"/><Texture TexSlot=\"main\" TexProps=\"male,backpack,01\" TexLink=\"\"/></ObjectUnit>"
        "</PlacedObjects>");
    DecorationSafetyContext safety;
    safety.excludedUnitTypeKeys.insert(QStringLiteral("commandcenter"));
    safety.keepAiTemplates = false; // Exercise the opt-in template serialization path.
    safety.referenceFilesByDoodadKey.insert(QStringLiteral("15"), {QStringLiteral("MapScript.galaxy")});
    safety.referenceFilesByDoodadKey.insert(QStringLiteral("2"), {QStringLiteral("Triggers")});
    safety.referenceFilesByUnitType.insert(QStringLiteral("marine"), {QStringLiteral("MapScript.galaxy")});
    safety.referenceFilesByDoodadType.insert(QStringLiteral("terrainobjectstarshipflorapoddoodadd"), {QStringLiteral("MapScript.galaxy")});
    GalaxyGenerationOptions options;
    options.useRegionNames = true;
    options.entireMapEntryZoneId = 8;
    const QVector<DecorZone> zones{{1, QStringLiteral("Map_1"), 0, 0, 20, 20},
                                  {8, QStringLiteral("Map_3"), 0, 0, 50, 50}};
    DecorationStreamingPlanner planner;
    const auto result = planner.createOptimizedArtifacts(source, zones, safety, options);
    QVERIFY2(result.valid, qPrintable(result.warnings.join(QStringLiteral("\n"))));
    QCOMPARE(result.removedDoodadIndices.size(), 1);
    QCOMPARE(result.removedUnitIndices.size(), 5);
    QCOMPARE(result.plan.unassignedDoodads.size(), 0);
    QCOMPARE(result.plan.unassignedUnits.size(), 0);
    QVERIFY(result.optimizedObjectsBytes.contains("CommandCenter"));
    QVERIFY(result.optimizedObjectsBytes.contains("Stalker"));
    QVERIFY(!result.optimizedObjectsBytes.contains("Marine"));
    QVERIFY(!result.optimizedObjectsBytes.contains("PurifierMineralField"));
    QVERIFY(result.galaxySource.contains(QStringLiteral("DecorOpt_CreateUnitV2")));
    QVERIFY(result.galaxySource.contains(QStringLiteral("libNtve_gf_TextureGroupApply(StringWord(properties, 11))")));
    QVERIFY(result.galaxySource.contains(QStringLiteral("!DecorOpt_UnitInitiallyHidden[")));
    QVERIFY(result.galaxySource.contains(QStringLiteral("UnitSetHeight")));
    QVERIFY(result.galaxySource.contains(QStringLiteral("UnitSetScale")));
    QVERIFY(result.galaxySource.contains(QStringLiteral("UnitSetPropertyInt(u, c_unitPropResources")));
    QByteArray preload;
    QString error;
    QVERIFY2(planner.generateRuntimePreload(result.plan, {}, &preload, &error), qPrintable(error));
    QVERIFY(preload.contains("PurifierMineralField"));
    QVERIFY(preload.contains("Variations=\"6\""));
    QByteArray restored;
    int doodads = 0, units = 0;
    QVERIFY2(planner.restoreObjectsFromGalaxy(result.optimizedObjectsBytes, result.galaxySource,
                                               &restored, &doodads, &units, &error), qPrintable(error));
    QCOMPARE(doodads, 1);
    QCOMPARE(units, 5);
    pugi::xml_document doc;
    QVERIFY(doc.load_buffer(restored.constData(), size_t(restored.size())));
    auto mineral = doc.child("PlacedObjects").find_child_by_attribute("ObjectUnit", "Id", "12");
    QVERIFY(!mineral.attribute("Player"));
    QCOMPARE(mineral.attribute("Resources").as_int(), 3200);
    QCOMPARE(mineral.attribute("Variation").as_int(), 6);
    QVERIFY(mineral.find_child_by_attribute("Flag", "Index", "HeightOffset"));
    auto factory = doc.child("PlacedObjects").find_child_by_attribute("ObjectUnit", "Id", "13");
    QVERIFY(factory.find_child_by_attribute("Flag", "Index", "UnitNoCreate"));
    QVERIFY(factory.find_child_by_attribute("AIFlag", "Index", "IsUseable"));
    auto civilian = doc.child("PlacedObjects").find_child_by_attribute("ObjectUnit", "Id", "17");
    QCOMPARE(QString::fromUtf8(civilian.child("Texture").attribute("TexProps").value()), QStringLiteral("male,backpack,01"));
    QVERIFY(civilian.find_child_by_attribute("Flag", "Index", "UnitHidden"));
    auto strict = safety;
    strict.keepReferencedTypes = true;
    const auto protectedTypes = planner.createOptimizedArtifacts(source, zones, strict, options);
    QVERIFY(protectedTypes.valid);
    QCOMPARE(protectedTypes.removedUnitIndices.size(), 3);
}

void CoreTests::decorationHiddenAiProtectionRequiresBothFlags()
{
    using namespace sc2dh::decor;
    const QByteArray objects = QByteArrayLiteral(
        "<PlacedObjects><ObjectUnit Id=\"1995243290\" UnitType=\"Barracks\" Player=\"10\" Position=\"39.5,133.5,0\"><Flag Index=\"UnitNoCreate\" Value=\"1\"/><Flag Index=\"UnitHidden\" Value=\"1\"/></ObjectUnit>"
        "<ObjectUnit Id=\"100000002\" UnitType=\"Barracks\" Player=\"10\" Position=\"40,134,0\"><AIFlag Index=\"IsUseable\" Value=\"1\"/></ObjectUnit>"
        "<ObjectUnit Id=\"100000003\" UnitType=\"SupplyDepot\" Player=\"10\" Position=\"41,134,0\"><Flag Index=\"UnitNoCreate\" Value=\"1\"/><Flag Index=\"UnitHidden\" Value=\"1\"/><AIFlag Index=\"IsUseable\" Value=\"0\"/></ObjectUnit>"
        "<ObjectUnit Id=\"100000004\" UnitType=\"Gateway\" Player=\"6\" Position=\"42,134,0\"><Flag Index=\"UnitNoCreate\" Value=\"1\"/><AIFlag Index=\"IsUseable\" Value=\"1\"/></ObjectUnit>"
        "<ObjectUnit Id=\"100000005\" UnitType=\"Marine\" Player=\"10\" Position=\"43,134,0\"/></PlacedObjects>");
    DecorationStreamingPlanner planner;
    const auto result = planner.createOptimizedArtifacts(objects, {{1, QStringLiteral("Area"), 0, 0, 100, 200}});
    QVERIFY(result.valid);
    QCOMPARE(result.removedUnitIndices, (QVector<int>{1, 2, 4}));
    QVERIFY(result.optimizedObjectsBytes.contains("1995243290"));
    QVERIFY(result.optimizedObjectsBytes.contains("100000004"));
    QCOMPARE(result.plan.units[0].stateFlags & 3, 3); // Screenshot: original hidden/no-create flags intact.
    QByteArray restored; QString error; int doodads=0, units=0;
    QVERIFY2(planner.restoreObjectsFromGalaxy(result.optimizedObjectsBytes, result.galaxySource, &restored, &doodads, &units, &error), qPrintable(error));
    pugi::xml_document doc;
    QVERIFY(doc.load_buffer(restored.constData(), size_t(restored.size())));
    auto explicitTrue = doc.child("PlacedObjects").find_child_by_attribute("ObjectUnit", "Id", "100000002");
    QVERIFY(explicitTrue.find_child_by_attribute("AIFlag", "Index", "IsUseable").attribute("Value").as_bool());
}

void CoreTests::decorationAiBuildingsFollowControllersAndStructureInheritance()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive writer is unavailable.");
#else
    using namespace sc2dh::decor;
    QTemporaryDir dir;
    const auto path = [&](const QString &name) { return QDir(dir.path()).filePath(name); };
    QByteArray info("IpaM");
    const auto u32 = [&](quint32 value) { for (int i=0; i<4; ++i) info += char((value >> (i*8)) & 255); };
    u32(39); info += QByteArray(24, '\0'); u32(3);
    for (const auto &player : {qMakePair(0, 3), qMakePair(1, 1), qMakePair(6, 2)}) {
        info += char(player.first); u32(player.second); u32(0xffffffff);
        info += '\0'; u32(0); u32(0); u32(0); info += '\0';
    }
    info += QByteArray(16, '\0');
    const QByteArray objects = QByteArrayLiteral(
        "<PlacedObjects><ObjectUnit Id=\"91341001\" UnitType=\"Barracks\" Player=\"6\" Position=\"5,5,0\"/>"
        "<ObjectUnit Id=\"91341002\" UnitType=\"Barracks\" Player=\"1\" Position=\"6,5,0\"/>"
        "<ObjectUnit Id=\"91341003\" UnitType=\"CustomDepot\" Player=\"6\" Position=\"7,5,0\"/>"
        "<ObjectUnit Id=\"91341004\" UnitType=\"Marine\" Player=\"6\" Position=\"8,5,0\"/>"
        "<ObjectUnit Id=\"91341005\" UnitType=\"Mobile\" Player=\"6\" Position=\"9,5,0\"/></PlacedObjects>");
    QString error;
    QVERIFY(createTestMpqArchive(path(QStringLiteral("Source.SC2Map")), {
        {QStringLiteral("Objects"), objects}, {QStringLiteral("MapInfo"), info},
        {QStringLiteral("MapScript.galaxy"), QByteArrayLiteral("include \"TriggerLibs/NativeLib\"\nvoid InitMap() {}\n")},
        {QStringLiteral("Base.SC2Data/GameData/UnitData.xml"), QByteArrayLiteral("<Catalog><CUnit id=\"CustomDepot\" parent=\"SupplyDepot\"/><CUnit id=\"Mobile\"><Attributes index=\"Structure\" value=\"0\"/></CUnit></Catalog>")}}, &error));
    DecorOptimizedMapRequest request;
    request.sourceArchivePath = path(QStringLiteral("Source.SC2Map"));
    request.outputArchivePath = path(QStringLiteral("Runtime.SC2Map"));
    request.safetyContext.keepAiBuildings = true; // Broader protection is an explicit option.
    request.zones = {{1, QStringLiteral("Area"), 0, 0, 20, 20}};
    const auto safety = DecorationMapCopyService().inspectSafety(request, &error);
    QCOMPARE(safety.aiPlayerSlots, (QSet<int>{6}));
    QVERIFY(safety.structureUnitTypes.contains(QStringLiteral("customdepot")));
    QVERIFY(!safety.structureUnitTypes.contains(QStringLiteral("mobile")));
    auto ordinary = request;
    ordinary.safetyContext.keepAiBuildings = false;
    const auto ordinarySafety = DecorationMapCopyService().inspectSafety(ordinary, &error);
    QCOMPARE(ordinarySafety.aiPlayerSlots, safety.aiPlayerSlots); // GUI can toggle the option after preflight.
    const auto ordinaryPlan = DecorationStreamingPlanner().createOptimizedArtifacts(objects, request.zones, ordinarySafety);
    QCOMPARE(ordinaryPlan.removedUnitIndices.size(), 5); // Visible AI buildings convert by default.
    const auto result = DecorationMapCopyService().createOptimizedCopy(request);
    QVERIFY2(result.success, qPrintable(result.error));
    QCOMPARE(result.removedUnits, 3);
    Sc2Archive archive; QByteArray actual;
    QVERIFY(archive.load(request.outputArchivePath, &error));
    QVERIFY(archive.readEntry(QStringLiteral("Objects"), &actual, &error));
    QVERIFY(actual.contains("91341001")); QVERIFY(actual.contains("91341003"));
    QVERIFY(!actual.contains("91341002")); QVERIFY(!actual.contains("91341004")); QVERIFY(!actual.contains("91341005"));
#endif
}

void CoreTests::decorationRuntimeInitializationKeepsDeclarationsFirst()
{
    using namespace sc2dh::galaxy;
    const QString script = QStringLiteral("// void InitMap() { fake(); }\nvoid InitMap();\nvoid InitMap() {\n    int player;\n    unit u = UnitLastCreated();\n    int[2] counts;\n    string example = \"int ignored; }\";\n    counts[0] = 1;\n}\n");
    const auto offset = afterFunctionDeclarations(script, QStringLiteral("InitMap"));
    QVERIFY(offset > script.indexOf(QStringLiteral("unit u")));
    QVERIFY(offset < script.indexOf(QStringLiteral("counts[0]")));
    QString injected = script;
    injected.insert(offset, QStringLiteral("\n    DecorOpt_Init();"));
    QVERIFY(declarationOrderErrors(injected).isEmpty());
    QVERIFY(!declarationOrderErrors(QStringLiteral("void InitMap() { PreloadObject(0, \"X\", false); int zoneId; }")).isEmpty());
    QVERIFY(!declarationOrderErrors(QStringLiteral("void F() { int[2] data; data[0] = 1; int late; }")).isEmpty());
    QByteArray connected; QString error;
    QVERIFY2(sc2dh::decor::DecorationStreamingPlanner().injectGalaxyInclude(script.toUtf8(), QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), &connected, &error), qPrintable(error));
    QVERIFY(declarationOrderErrors(QString::fromUtf8(connected)).isEmpty());
}

void CoreTests::decorationModelsPreventVariantFallbackAndRestoreExactly()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive writer is unavailable.");
#else
    using namespace sc2dh::decor;
    const QByteArray objects = QByteArrayLiteral(
        "<PlacedObjects><ObjectDoodad Id=\"144850110\" Type=\"Aiur_Temple_GiantWalls_Long\" Position=\"10,10,0\" Variation=\"6\"/>"
        "<ObjectDoodad Id=\"972109307\" Type=\"Aiur_City_Platform\" Position=\"11,10,0\" Variation=\"1\"/>"
        "<ObjectDoodad Id=\"833600001\" Type=\"AliasDecor\" Position=\"12,10,0\" Variation=\"2\"/>"
        "<ObjectUnit Id=\"833600002\" UnitType=\"Factory\" Player=\"6\" Position=\"13,10,0\"><Flag Index=\"UnitNoCreate\" Value=\"1\"/><Flag Index=\"UnitHidden\" Value=\"1\"/></ObjectUnit></PlacedObjects>");
    const QByteArray actors = QByteArrayLiteral("<Catalog><CActorDoodad id=\"AliasDecor\"><Model value=\"SharedModel\"/></CActorDoodad></Catalog>");
    const QByteArray models = QByteArrayLiteral("<Catalog><!-- retain --><CModel id=\"SharedModel\"><Model value=\"Assets/Custom.m3\"/><VariationCount value=\"3\"/><Flags index=\"VariationFallback\" value=\"1\"/><Flags index=\"VariationPreload\" value=\"0\"/></CModel><CModel id=\"Unrelated\"><Flags index=\"VariationFallback\" value=\"1\"/></CModel></Catalog>");
    for (bool existing : {false, true}) for (bool sidecars : {false, true}) {
        QTemporaryDir dir;
        const auto path = [&](const QString &name) { return QDir(dir.path()).filePath(name); };
        const QString modelEntry = QStringLiteral("Base.SC2Data/GameData/ModelData.xml");
        QHash<QString, QByteArray> entries{{QStringLiteral("Objects"), objects},
            {QStringLiteral("MapScript.galaxy"), QByteArrayLiteral("include \"TriggerLibs/NativeLib\"\nvoid InitMap() {}\n")},
            {QStringLiteral("Base.SC2Data/GameData/ActorData.xml"), actors}};
        if (existing) entries.insert(modelEntry, models);
        QString error;
        QVERIFY2(createTestMpqArchive(path(QStringLiteral("Source.SC2Map")), entries, &error), qPrintable(error));
        DecorOptimizedMapRequest request;
        request.sourceArchivePath = path(QStringLiteral("Source.SC2Map"));
        request.outputArchivePath = path(QStringLiteral("Runtime.SC2Map"));
        request.zones = {{1, QStringLiteral("Area"), 0, 0, 20, 20}};
        request.writeRestoreSidecars = sidecars;
        DecorationMapCopyService service;
        const auto result = service.createOptimizedCopy(request);
        QVERIFY2(result.success, qPrintable(result.error));
        QCOMPARE(result.removedDoodads, 3);
        QCOMPARE(result.removedUnits, 0); // AI base template is native.
        Sc2Archive archive;
        QVERIFY(archive.load(request.outputArchivePath, &error));
        QByteArray data, runtime, remaining;
        QVERIFY(archive.readEntry(modelEntry, &data, &error));
        QVERIFY(archive.readEntry(request.runtimeEntry, &runtime, &error));
        QVERIFY(archive.readEntry(QStringLiteral("Objects"), &remaining, &error));
        QVERIFY2(sc2dh::galaxy::declarationOrderErrors(QString::fromUtf8(runtime)).isEmpty(), runtime.constData());
        QString invalidOrder = QString::fromUtf8(runtime);
        invalidOrder.replace(QStringLiteral("int zoneId;\n    DecorOpt_PreloadVariants();"), QStringLiteral("DecorOpt_PreloadVariants();\n    int zoneId;"));
        QVERIFY(!sc2dh::galaxy::declarationOrderErrors(invalidOrder).isEmpty()); // The reported line-427 regression.
        QVERIFY(remaining.contains("UnitNoCreate"));
        pugi::xml_document doc;
        QVERIFY(doc.load_buffer(data.constData(), size_t(data.size())));
        for (const auto &id : {"Aiur_Temple_GiantWalls_Long", "Aiur_City_Platform", "SharedModel"}) {
            auto model = doc.child("Catalog").find_child_by_attribute("CModel", "id", id);
            QVERIFY(model);
            QCOMPARE(model.find_child_by_attribute("Flags", "index", "VariationPreload").attribute("value").as_int(), 1);
            QCOMPARE(model.find_child_by_attribute("Flags", "index", "VariationFallback").attribute("value").as_int(), 0);
            QVERIFY(runtime.contains(QByteArray("PreloadObject(c_gameCatalogModel, \"") + id + "\", false)"));
        }
        QVERIFY(!doc.child("Catalog").find_child_by_attribute("id", "AliasDecor"));
        if (existing) {
            QCOMPARE(doc.child("Catalog").find_child_by_attribute("id", "SharedModel").child("Model").attribute("value").as_string(), "Assets/Custom.m3");
            QCOMPARE(doc.child("Catalog").find_child_by_attribute("id", "Unrelated").child("Flags").attribute("value").as_int(), 1);
        }
        const QString restoredPath = path(QStringLiteral("Restored.SC2Map"));
        const auto restored = sidecars ? service.restoreOptimizedCopy({request.outputArchivePath, restoredPath})
                                      : service.restoreGalaxyCopy({request.outputArchivePath, restoredPath});
        QVERIFY2(restored.success, qPrintable(restored.error));
        QVERIFY(archive.load(restoredPath, &error));
        if (existing) { QVERIFY(archive.readEntry(modelEntry, &data, &error)); QCOMPARE(data, models); }
        else QVERIFY(!archive.readEntry(modelEntry, &data, nullptr));
        // Later model edits must never be overwritten during restoration.
        QVERIFY(archive.load(request.outputArchivePath, &error));
        QVERIFY(archive.readEntry(modelEntry, &data, &error));
        data += "<!-- edited -->";
        const auto tampered = path(QStringLiteral("Edited.SC2Map"));
        QVERIFY(archive.saveCopy(tampered, {{modelEntry, data}}, {}, &error));
        const auto rejected = service.restoreGalaxyCopy({tampered, path(QStringLiteral("Rejected.SC2Map"))});
        QVERIFY(!rejected.success);
        QVERIFY(rejected.error.contains(QStringLiteral("ModelData.xml")));
    }
#endif
}

void CoreTests::decorationExtendedUnitRuntimeMatchesPublicApi()
{
    QFile apiFile(QFINDTESTDATA("fixtures/decor_unit_runtime_api.galaxy"));
    QVERIFY(apiFile.open(QIODevice::ReadOnly));
    struct Signature { QString result; QStringList parameters; };
    QHash<QString, Signature> api;
    const QRegularExpression declaration(QStringLiteral(R"((\w+)\s+(\w+)\s*\(([^)]*)\)\s*;)"));
    auto declarations = declaration.globalMatch(QString::fromUtf8(apiFile.readAll()));
    while (declarations.hasNext()) {
        const auto d = declarations.next();
        Signature signature{d.captured(1), {}};
        for (const auto &parameter : d.captured(3).split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const QString value = parameter.trimmed();
            if (!value.isEmpty()) signature.parameters << value.section(QRegularExpression(QStringLiteral("\\s+")), 0, 0);
        }
        api.insert(d.captured(2), signature);
    }
    QCOMPARE(api.size(), 19);
    sc2dh::decor::DecorationSafetyContext runtimeSafety;
    runtimeSafety.keepAiTemplates = false;
    const auto generated = sc2dh::decor::DecorationStreamingPlanner().createOptimizedArtifacts(
        QByteArrayLiteral("<PlacedObjects><ObjectUnit Id=\"1\" UnitType=\"Marine\" Player=\"6\" Position=\"5,5,0\" Scale=\"2,2,2\" Variation=\"1\"><Flag Index=\"UnitHidden\" Value=\"1\"/></ObjectUnit></PlacedObjects>"),
        {{1, QStringLiteral("Area"), 0, 0, 20, 20}}, runtimeSafety);
    QVERIFY(generated.valid);
    const QString &galaxy = generated.galaxySource;
    const QRegularExpression localDeclaration(QStringLiteral(R"(\b(int|void|bool|actor)\s+(DecorOpt_\w+)\s*\(([^)]*)\)\s*\{)"));
    auto locals = localDeclaration.globalMatch(galaxy);
    while (locals.hasNext()) {
        const auto d = locals.next();
        Signature signature{d.captured(1), {}};
        for (const auto &parameter : d.captured(3).split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const QString value = parameter.trimmed();
            if (!value.isEmpty()) signature.parameters << value.section(QRegularExpression(QStringLiteral("\\s+")), 0, 0);
        }
        api.insert(d.captured(2), signature);
    }
    const auto start = galaxy.indexOf(QStringLiteral("void DecorOpt_CreateUnitV2("));
    QVERIFY(start >= 0);
    const auto end = galaxy.indexOf(QStringLiteral("\n}\n\n"), start);
    QVERIFY(end > start);
    const QString helper = galaxy.mid(start, end + 3 - start);
    const auto validate = [&](const QString &source) {
        QStringList errors;
        QHash<QString, QString> variables;
        const QRegularExpression variable(QStringLiteral(R"(\b(unit|actor|string|int|fixed|bool)\s+(\w+)\b)"));
        auto matches = variable.globalMatch(source);
        while (matches.hasNext()) { const auto m = matches.next(); variables.insert(m.captured(2), m.captured(1)); }
        bool complete = true;
        const auto tokens = sc2dh::galaxy::lex(source, &complete);
        if (!complete) errors << QStringLiteral("Incomplete Galaxy tokens");
        for (int i = 0; i + 1 < tokens.size(); ++i) {
            const auto &name = tokens[i].raw;
            if (tokens[i].literal || !QRegularExpression(QStringLiteral("^[A-Za-z_][A-Za-z0-9_]*$")).match(name).hasMatch()
                || tokens[i+1].raw != QStringLiteral("(") || name == QStringLiteral("if")
                || name == QStringLiteral("while") || (i > 0 && tokens[i-1].raw == QStringLiteral("void"))) continue;
            if (!api.contains(name)) { errors << QStringLiteral("Unknown API: %1").arg(name); continue; }
            QVector<QVector<sc2dh::galaxy::Token>> arguments;
            int depth = 1, argumentStart = i + 2;
            for (int j = argumentStart; j < tokens.size(); ++j) {
                if (tokens[j].raw == QStringLiteral("(")) ++depth;
                if (tokens[j].raw == QStringLiteral(")")) --depth;
                if (depth == 0 || (depth == 1 && tokens[j].raw == QStringLiteral(","))) {
                    if (j > argumentStart) arguments << tokens.mid(argumentStart, j - argumentStart);
                    argumentStart = j + 1;
                    if (depth == 0) break;
                }
            }
            const auto signature = api.value(name);
            if (arguments.size() != signature.parameters.size()) { errors << QStringLiteral("Arity: %1").arg(name); continue; }
            for (int j = 0; j < arguments.size(); ++j) {
                const auto &argument = arguments[j];
                QString actual;
                if (argument.size() == 1) {
                    const auto &token = argument.front();
                    actual = token.literal ? QStringLiteral("string") : variables.value(token.raw);
                    if (token.raw == QStringLiteral("true") || token.raw == QStringLiteral("false")) actual = QStringLiteral("bool");
                    if (token.raw.startsWith(QStringLiteral("c_")) || QRegularExpression(QStringLiteral("^[0-9]+$")).match(token.raw).hasMatch()) actual = QStringLiteral("int");
                } else if (argument[1].raw == QStringLiteral("(") && api.contains(argument[0].raw)) actual = api.value(argument[0].raw).result;
                const auto &expected = signature.parameters[j];
                if (!actual.isEmpty() && actual != expected && !(actual == QStringLiteral("int") && expected == QStringLiteral("fixed")))
                    errors << QStringLiteral("Type: %1 argument %2 expects %3, got %4").arg(name).arg(j+1).arg(expected, actual);
            }
        }
        return errors;
    };
    const auto errors = validate(helper);
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join(QLatin1Char('\n'))));
    // Prove this contract check detects the two runtime compilation regressions.
    QString wrongOrder = helper;
    wrongOrder.replace(QStringLiteral("unitType, \"Model\", player"), QStringLiteral("unitType, player, \"Model\""));
    QVERIFY(!validate(wrongOrder).isEmpty());
    QString nonexistent = helper;
    nonexistent.replace(QStringLiteral("libNtve_gf_ShowHideUnit(u, false)"), QStringLiteral("UnitShow(u, false)"));
    QVERIFY(validate(nonexistent).contains(QStringLiteral("Unknown API: UnitShow")));
}

void CoreTests::decorationMapCopyPreloadsNativeVariants()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive writer is unavailable.");
#else
    using namespace sc2dh::decor;
    const QByteArray placements = QByteArrayLiteral(
        "<PlacedObjects><ObjectDoodad Id=\"144850110\" Type=\"Aiur_Temple_GiantWalls_Long\" Position=\"97.1516,233.7363,11.7414\" Variation=\"6\"/>"
        "<ObjectDoodad Id=\"972109307\" Type=\"Aiur_City_Platform\" Position=\"183,177.5,-4.0354\" Variation=\"1\" Scale=\"4,4,4\"/>"
        "<ObjectDoodad Id=\"33\" Type=\"Aiur_City_Platform\" Position=\"182,177.5,-4.0354\" Variation=\"1\"/>"
        "<ObjectDoodad Id=\"34\" Type=\"Outside\" Position=\"500,500,0\" Variation=\"3\"/></PlacedObjects>");
    const QByteArray originalPreload = QByteArrayLiteral(
        "<?xml version=\"1.0\"?><Preload><!-- keep -->"
        "<Asset path=\"Custom.m3\" Type=\"Model\"/>"
        "<Actor id=\"Aiur_Temple_GiantWalls_Long\" Variations=\"1,5\"/>"
        "<Actor id=\"Unrelated\" Variations=\"2\"/></Preload>");
    for (bool existing : {false, true}) for (bool sidecars : {false, true}) {
        QTemporaryDir dir;
        const auto path = [&](const QString &name) { return QDir(dir.path()).filePath(name); };
        QHash<QString, QByteArray> entries{
            {QStringLiteral("Objects"), placements},
            {QStringLiteral("MapScript.galaxy"), QByteArrayLiteral("include \"TriggerLibs/NativeLib\"\nvoid InitMap() {}\n")}};
        if (existing) entries.insert(QStringLiteral("Preload.xml"), originalPreload);
        QString error;
        QVERIFY2(createTestMpqArchive(path(QStringLiteral("source.SC2Map")), entries, &error), qPrintable(error));
        DecorOptimizedMapRequest request;
        request.sourceArchivePath = path(QStringLiteral("source.SC2Map"));
        request.outputArchivePath = path(QStringLiteral("runtime.SC2Map"));
        request.zones = {{1, QStringLiteral("Map"), 0, 0, 300, 300}};
        request.writeRestoreSidecars = sidecars;
        const auto converted = DecorationMapCopyService().createOptimizedCopy(request);
        QVERIFY2(converted.success, qPrintable(converted.error));
        QCOMPARE(converted.removedDoodads, 3);
        Sc2Archive runtime;
        QByteArray preload, galaxy;
        QVERIFY(runtime.load(request.outputArchivePath, &error));
        QVERIFY(runtime.readEntry(QStringLiteral("Preload.xml"), &preload, &error));
        QVERIFY(runtime.readEntry(request.runtimeEntry, &galaxy, &error));
        QVERIFY(!galaxy.contains("PreloadModel(modelPath"));
        pugi::xml_document doc;
        QVERIFY(doc.load_buffer(preload.constData(), size_t(preload.size())));
        auto root = doc.child("Preload");
        QCOMPARE(QString::fromUtf8(root.find_child_by_attribute("Actor", "id", "Aiur_Temple_GiantWalls_Long").attribute("Variations").value()),
                 existing ? QStringLiteral("1,5,6") : QStringLiteral("6"));
        QCOMPARE(QString::fromUtf8(root.find_child_by_attribute("Actor", "id", "Aiur_City_Platform").attribute("Variations").value()), QStringLiteral("1"));
        QVERIFY(!root.find_child_by_attribute("Actor", "id", "Outside"));
        if (existing) QCOMPARE(QString::fromUtf8(root.child("Asset").attribute("path").value()), QStringLiteral("Custom.m3"));
        for (bool exact : {false, true}) {
            if (exact && !sidecars) continue;
            const DecorRestoreMapRequest restoreRequest{request.outputArchivePath, path(exact ? QStringLiteral("exact.SC2Map") : QStringLiteral("restored.SC2Map"))};
            const auto restored = exact ? DecorationMapCopyService().restoreOptimizedCopy(restoreRequest)
                                        : DecorationMapCopyService().restoreGalaxyCopy(restoreRequest);
            QVERIFY2(restored.success, qPrintable(restored.error));
            Sc2Archive archive;
            QByteArray bytes;
            QVERIFY(archive.load(restored.outputArchivePath, &error));
            QCOMPARE(archive.readEntry(QStringLiteral("Preload.xml"), &bytes, nullptr), existing);
            if (existing) QCOMPARE(bytes, originalPreload);
            QCOMPARE(restored.restoredDoodads, 3);
        }
        const QString tampered = path(QStringLiteral("tampered.SC2Map"));
        QVERIFY(runtime.saveCopy(tampered, {{QStringLiteral("Preload.xml"), preload + "<!-- user edit -->"}}, {}, &error));
        const auto refused = DecorationMapCopyService().restoreGalaxyCopy({tampered, path(QStringLiteral("refused.SC2Map"))});
        QVERIFY(!refused.success);
        QVERIFY(refused.error.contains(QStringLiteral("Preload.xml changed")));
        QVERIFY(!QFileInfo::exists(refused.outputArchivePath));
    }
    DecorationStreamingPlanner planner;
    const auto plan = planner.buildPlan(placements, {{1, QStringLiteral("Map"), 0, 0, 300, 300}});
    QByteArray output;
    QString error;
    QVERIFY(!planner.generateRuntimePreload(plan, QByteArrayLiteral("<Broken/>"), &output, &error));
    QVERIFY(!planner.generateRuntimePreload(plan, QByteArrayLiteral("<Preload><Actor id=\"Aiur_City_Platform\" Variations=\"bad\"/></Preload>"), &output, &error));
#endif
}

void CoreTests::decorationMapCopyRestoresUnitsWithoutCatalogChanges()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive writer is unavailable.");
#else
    using namespace sc2dh::decor;
    for (bool sidecars : {false, true}) {
        QTemporaryDir dir;
        const auto path = [&](const QString &name) { return QDir(dir.path()).filePath(name); };
        const QByteArray actors = QByteArrayLiteral("<Catalog><CActorUnit id=\"Marine\"><Scale value=\"1.5\"/></CActorUnit></Catalog>");
        QString error;
        QVERIFY2(createTestMpqArchive(path(QStringLiteral("source.SC2Map")), {
            {QStringLiteral("Objects"), QByteArrayLiteral("<PlacedObjects><ObjectUnit Id=\"33\" UnitType=\"Marine\" Player=\"10\" Position=\"20,30,0\" Rotation=\"1.3456789\"/></PlacedObjects>")},
            {QStringLiteral("MapScript.galaxy"), QByteArrayLiteral("include \"TriggerLibs/NativeLib\"\nvoid InitMap() {}\n")},
            {QStringLiteral("Base.SC2Data/GameData/ActorData.xml"), actors}
        }, &error), qPrintable(error));
        DecorOptimizedMapRequest request;
        request.sourceArchivePath = path(QStringLiteral("source.SC2Map"));
        request.outputArchivePath = path(QStringLiteral("runtime.SC2Map"));
        request.zones = {{1, QStringLiteral("Map"), 0, 0, 50, 50}};
        request.writeRestoreSidecars = sidecars;
        const auto converted = DecorationMapCopyService().createOptimizedCopy(request);
        QVERIFY2(converted.success, qPrintable(converted.error));
        QCOMPARE(converted.removedDoodads, 0);
        QCOMPARE(converted.removedUnits, 1);
        const auto restored = DecorationMapCopyService().restoreGalaxyCopy({request.outputArchivePath, path(QStringLiteral("restored.SC2Map"))});
        QVERIFY2(restored.success, qPrintable(restored.error));
        QCOMPARE(restored.restoredUnits, 1);
        Sc2Archive archive;
        QByteArray bytes;
        QVERIFY(archive.load(restored.outputArchivePath, &error));
        QVERIFY(archive.readEntry(QStringLiteral("Base.SC2Data/GameData/ActorData.xml"), &bytes, &error));
        QCOMPARE(bytes, actors);
        QVERIFY(archive.readEntry(QStringLiteral("Objects"), &bytes, &error));
        pugi::xml_document doc;
        QVERIFY(doc.load_buffer(bytes.constData(), size_t(bytes.size())));
        const auto unit = doc.child("PlacedObjects").child("ObjectUnit");
        QCOMPARE(QString::fromUtf8(unit.attribute("Id").value()), QStringLiteral("33"));
        QCOMPARE(QString::fromUtf8(unit.attribute("Player").value()), QStringLiteral("10"));
        QCOMPARE(QString::fromUtf8(unit.attribute("Rotation").value()), QStringLiteral("1.3456789"));
    }
#endif
}

void CoreTests::decorationMapCopyServiceCreatesOptimizedArchive()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive writer is unavailable.");
#else
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const QString sourcePath = QDir(dir.path()).absoluteFilePath(QStringLiteral("DecorSource.SC2Map"));
    const QString outputPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("DecorSource_DecorOptimized.SC2Map"));
    const QByteArray objects = QByteArrayLiteral(
        "ObjectDoodad { Id = 31 Name = \"ReferencedVisual\" Type = \"TreeVisual\" Position = (10, 10, 0) }\n"
        "ObjectDoodad { Id = 32 Name = \"StaticBlock\" Type = \"PathingBlocker\" Position = (11, 11, 0) Flags = \"Pathing\" }\n"
        "ObjectDoodad { Id = 33 Name = \"FreeVisual\" Type = \"RockVisual\" Position = (12, 12, 0) }\n"
        "ObjectDoodad { Id = 34 Name = \"ManualRight\" Type = \"CrystalVisual\" Position = (13, 12, 0) }\n"
        "ObjectDoodad { Id = 35 Name = \"KeepStatic\" Type = \"GrassVisual\" Position = (14, 12, 0) }\n"
        "ObjectDoodad { Id = 36 Name = \"FootprintFromData\" Type = \"BridgeVisual\" Position = (15, 12, 0) }\n"
        "ObjectDoodad { Id = 37 Name = \"TriggerOnlyVisual\" Type = \"TreeVisual\" Position = (16, 12, 0) }\n"
        "ObjectUnit { Id = 86 Unit = \"VerificationUnit\" Player = 5 Position = (17, 12, 0) Rotation = 1.5707963267948966 }\n"
        "ObjectUnit { Id = 87 Unit = \"VerificationUnit\" Player = 5 Position = (18, 12, 0) }\n");
    const QByteArray componentList = QByteArrayLiteral(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<Components><DataComponent Type=\"gada\"/></Components>\n");
    const QByteArray mapScript = QByteArrayLiteral(
        "include \"TriggerLibs/NativeLib\"\n"
        "void InitMap() { TriggerDebugOutput(1, StringToText(\"ReferencedVisual\"), true); UnitFromId(87); }\n");

    QString error;
    QVERIFY2(createTestMpqArchive(sourcePath,
                                  {
                                      {QStringLiteral("Objects"), objects},
                                      {QStringLiteral("ComponentList.SC2Components"), componentList},
                                      {QStringLiteral("MapScript.galaxy"), mapScript},
                                      {QStringLiteral("Triggers"), QByteArrayLiteral(
                                          "<TriggerData><Element Value=\"37\"/></TriggerData>")},
                                      {QStringLiteral("Base.SC2Data/GameData/UnitData.xml"),
                                       QByteArrayLiteral("<Catalog><CUnit id=\"VerificationUnit\"/><CDoodad id=\"BridgeVisual\"><Footprint value=\"Footprint2x2\"/></CDoodad></Catalog>")}
                                  },
                                  &error),
             qPrintable(error));

    sc2dh::decor::DecorOptimizedMapRequest oneZoneRequest;
    oneZoneRequest.sourceArchivePath = sourcePath;
    oneZoneRequest.outputArchivePath = QDir(dir.path()).absoluteFilePath(QStringLiteral("OneZone_DecorOptimized.SC2Map"));
    oneZoneRequest.zones = {
        {1, QStringLiteral("OnlyZone"), 0.0, 0.0, 50.0, 50.0}
    };
    const sc2dh::decor::DecorOptimizedMapResult oneZoneResult =
        sc2dh::decor::DecorationMapCopyService().createOptimizedCopy(oneZoneRequest);
    QVERIFY2(oneZoneResult.success, qPrintable(oneZoneResult.error));
    QVERIFY(QFileInfo::exists(oneZoneRequest.outputArchivePath));
    QVERIFY(oneZoneResult.removedDoodads > 0);
    QCOMPARE(oneZoneResult.removedUnits, 1);
    Sc2Archive oneZoneOptimized;
    QVERIFY2(oneZoneOptimized.load(oneZoneRequest.outputArchivePath, &error), qPrintable(error));
    QByteArray oneZoneRuntime;
    QVERIFY2(oneZoneOptimized.readEntry(QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), &oneZoneRuntime, &error), qPrintable(error));
    QVERIFY(QString::fromUtf8(oneZoneRuntime).contains(QStringLiteral("void Create_Game_area_1()")));
    QByteArray oneZoneObjects;
    QVERIFY2(oneZoneOptimized.readEntry(QStringLiteral("Objects"), &oneZoneObjects, &error), qPrintable(error));
    QVERIFY(!QString::fromUtf8(oneZoneObjects).contains(QStringLiteral("FreeVisual")));
    QVERIFY(!QString::fromUtf8(oneZoneObjects).contains(QStringLiteral("Id = 86")));
    QVERIFY(QString::fromUtf8(oneZoneObjects).contains(QStringLiteral("Id = 87")));

    sc2dh::decor::DecorOptimizedMapRequest dryRunRequest = oneZoneRequest;
    dryRunRequest.outputArchivePath = QDir(dir.path()).absoluteFilePath(QStringLiteral("DryRunMustNotExist.SC2Map"));
    dryRunRequest.dryRun = true;
    const sc2dh::decor::DecorOptimizedMapResult dryRunResult =
        sc2dh::decor::DecorationMapCopyService().createOptimizedCopy(dryRunRequest);
    QVERIFY2(dryRunResult.success, qPrintable(dryRunResult.error));
    QVERIFY(dryRunResult.dryRun);
    QVERIFY(dryRunResult.sourceUnchanged);
    QCOMPARE(dryRunResult.sourceSha256Before, dryRunResult.sourceSha256After);
    QVERIFY(!QFileInfo::exists(dryRunRequest.outputArchivePath));

    const QString visibilityOutputPath =
        QDir(dir.path()).absoluteFilePath(QStringLiteral("DecorSource_DecorVisibility.SC2Map"));
    sc2dh::decor::DecorOptimizedMapRequest visibilityRequest;
    visibilityRequest.sourceArchivePath = sourcePath;
    visibilityRequest.outputArchivePath = visibilityOutputPath;
    visibilityRequest.zones = {
        {1, QStringLiteral("VisibilityZone"), 0.0, 0.0, 50.0, 50.0}
    };
    visibilityRequest.safetyContext.excludedDoodadKeys.insert(QStringLiteral("keepstatic"));
    visibilityRequest.galaxyOptions.functionPrefix = QStringLiteral("KSPDecor");
    visibilityRequest.galaxyOptions.batchLimit = 4;
    visibilityRequest.mode = sc2dh::decor::DecorationOptimizationMode::VisibilityOnly;
    const sc2dh::decor::DecorOptimizedMapResult visibilityResult =
        sc2dh::decor::DecorationMapCopyService().createOptimizedCopy(visibilityRequest);
    QVERIFY2(visibilityResult.success,
             qPrintable(visibilityResult.error + QStringLiteral(" ") + visibilityResult.warnings.join(QStringLiteral("; "))));
    QCOMPARE(visibilityResult.removedDoodads, 0);
    QVERIFY(visibilityResult.visibilityControlledDoodads > 0);
    QVERIFY(visibilityResult.objectsPreserved);
    QVERIFY(visibilityResult.fullAnalysisVerified);

    Sc2Archive visibilityArchive;
    QVERIFY2(visibilityArchive.load(visibilityOutputPath, &error), qPrintable(error));
    QByteArray visibilityObjects;
    QVERIFY2(visibilityArchive.readEntry(QStringLiteral("Objects"), &visibilityObjects, &error), qPrintable(error));
    QCOMPARE(visibilityObjects, objects);
    QByteArray visibilityComponentList;
    QVERIFY2(visibilityArchive.readEntry(QStringLiteral("ComponentList.SC2Components"),
                                         &visibilityComponentList,
                                         &error),
             qPrintable(error));
    QCOMPARE(visibilityComponentList, componentList);
    QByteArray visibilityRuntime;
    QVERIFY2(visibilityArchive.readEntry(QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), &visibilityRuntime, &error),
             qPrintable(error));
    const QString visibilityRuntimeText = QString::fromUtf8(visibilityRuntime);
    QVERIFY(visibilityRuntimeText.contains(QStringLiteral("void DecorOpt_HideZone(int zoneId)")));
    QVERIFY(visibilityRuntimeText.contains(QStringLiteral("void DecorOpt_RestoreZone(int zoneId)")));
    QVERIFY(visibilityRuntimeText.contains(QStringLiteral("void KSPDecor_Restore_1()")));
    QVERIFY(!visibilityRuntimeText.contains(QStringLiteral("DoodadFromId(31)")));
    QVERIFY(!visibilityRuntimeText.contains(QStringLiteral("DoodadFromId(32)")));
    QVERIFY(!visibilityRuntimeText.contains(QStringLiteral("DoodadFromId(35)")));
    QVERIFY(!visibilityRuntimeText.contains(QStringLiteral("DoodadFromId(36)")));
    QVERIFY(!visibilityRuntimeText.contains(QStringLiteral("DoodadFromId(37)")));

    const QString opaqueMetadataSourcePath =
        QDir(dir.path()).absoluteFilePath(QStringLiteral("VisibilityOpaqueMetadataSource.SC2Map"));
    const QString opaqueMetadataOutputPath =
        QDir(dir.path()).absoluteFilePath(QStringLiteral("VisibilityOpaqueMetadataOutput.SC2Map"));
    QVERIFY2(createTestMpqArchive(opaqueMetadataSourcePath,
                                  {
                                      {QStringLiteral("Objects"), QByteArrayLiteral(
                                          "ObjectDoodad { Id = 91 Name = \"FreeVisual\" Type = \"TreeVisual\" Position = (10, 10, 0) }\n")},
                                      {QStringLiteral("MapScript.galaxy"), QByteArrayLiteral(
                                          "include \"TriggerLibs/NativeLib\"\nvoid InitMap() {\n}\n")},
                                      {QStringLiteral("MapInfo"), QByteArray::fromHex("00010203")},
                                      {QStringLiteral("Base.SC2Data/GameData/UnitData.xml"), QByteArrayLiteral("<Catalog/>")}
                                  },
                                  &error),
             qPrintable(error));
    sc2dh::decor::DecorOptimizedMapRequest opaqueMetadataRequest;
    opaqueMetadataRequest.sourceArchivePath = opaqueMetadataSourcePath;
    opaqueMetadataRequest.outputArchivePath = opaqueMetadataOutputPath;
    opaqueMetadataRequest.zones = {{1, QStringLiteral("VisibilityZone"), 0.0, 0.0, 50.0, 50.0}};
    opaqueMetadataRequest.mode = sc2dh::decor::DecorationOptimizationMode::VisibilityOnly;
    const sc2dh::decor::DecorOptimizedMapResult opaqueMetadataResult =
        sc2dh::decor::DecorationMapCopyService().createOptimizedCopy(opaqueMetadataRequest);
    QVERIFY2(opaqueMetadataResult.success, qPrintable(opaqueMetadataResult.error));
    QVERIFY(opaqueMetadataResult.objectsPreserved);
    QVERIFY(std::any_of(opaqueMetadataResult.warnings.cbegin(), opaqueMetadataResult.warnings.cend(),
                        [](const QString &warning) {
                            return warning.contains(QStringLiteral("opaque non-executable metadata"));
                        }));

    const QString opaqueMetadataActorOutputPath =
        QDir(dir.path()).absoluteFilePath(QStringLiteral("ActorOpaqueMetadataOutput.SC2Map"));
    sc2dh::decor::DecorOptimizedMapRequest opaqueMetadataActorRequest = opaqueMetadataRequest;
    opaqueMetadataActorRequest.outputArchivePath = opaqueMetadataActorOutputPath;
    opaqueMetadataActorRequest.mode = sc2dh::decor::DecorationOptimizationMode::RecreateActors;
    const sc2dh::decor::DecorOptimizedMapResult opaqueMetadataActorResult =
        sc2dh::decor::DecorationMapCopyService().createOptimizedCopy(opaqueMetadataActorRequest);
    QVERIFY2(opaqueMetadataActorResult.success, qPrintable(opaqueMetadataActorResult.error));
    QCOMPARE(opaqueMetadataActorResult.removedDoodads, 1);
    Sc2Archive opaqueMetadataActorArchive;
    QVERIFY2(opaqueMetadataActorArchive.load(opaqueMetadataActorOutputPath, &error), qPrintable(error));
    QByteArray opaqueMetadataActorObjects;
    QVERIFY2(opaqueMetadataActorArchive.readEntry(QStringLiteral("Objects"),
                                                  &opaqueMetadataActorObjects,
                                                  &error),
             qPrintable(error));
    QVERIFY(!opaqueMetadataActorObjects.contains("FreeVisual"));

    sc2dh::decor::DecorOptimizedMapRequest request;
    request.sourceArchivePath = sourcePath;
    request.outputArchivePath = outputPath;
    request.zones = {
        {1, QStringLiteral("ZoneA"), 0.0, 0.0, 50.0, 50.0},
        {2, QStringLiteral("ZoneB"), 100.0, 0.0, 150.0, 50.0}
    };
    request.safetyContext.forcedZoneByDoodadKey.insert(QStringLiteral("manualright"), 2);
    request.safetyContext.excludedDoodadKeys.insert(QStringLiteral("keepstatic"));
    request.writeRestoreSidecars = true;
    request.galaxyOptions.functionPrefix = QStringLiteral("NAME_OUT_FUNK");
    request.galaxyOptions.batchLimit = 4;

    const sc2dh::decor::DecorOptimizedMapResult result =
        sc2dh::decor::DecorationMapCopyService().createOptimizedCopy(request);
    QVERIFY2(result.success, qPrintable(result.error + QStringLiteral(" ") + result.warnings.join(QStringLiteral("; "))));
    QCOMPARE(result.outputArchivePath, outputPath);
    QCOMPARE(result.removedDoodads, 2);
    QVERIFY(result.fullAnalysisVerified);
    QVERIFY(result.verifiedScannedFiles >= 3);
    QVERIFY(result.verifiedDataNodes >= 1);
    QVERIFY(result.verificationParseErrors.isEmpty());
    QVERIFY(QFileInfo::exists(sourcePath));
    QVERIFY(QFileInfo::exists(outputPath));

    // A failed overwrite request must never pre-delete the existing output.
    QFile outputBeforeInvalidOverwrite(outputPath);
    QVERIFY(outputBeforeInvalidOverwrite.open(QIODevice::ReadOnly));
    const QByteArray outputBytesBeforeInvalidOverwrite = outputBeforeInvalidOverwrite.readAll();
    outputBeforeInvalidOverwrite.close();
    sc2dh::decor::DecorOptimizedMapRequest invalidOverwriteRequest = request;
    invalidOverwriteRequest.overwriteExisting = true;
    invalidOverwriteRequest.galaxyOptions.batchLimit = 0;
    const sc2dh::decor::DecorOptimizedMapResult invalidOverwriteResult =
        sc2dh::decor::DecorationMapCopyService().createOptimizedCopy(invalidOverwriteRequest);
    QVERIFY(!invalidOverwriteResult.success);
    QFile outputAfterInvalidOverwrite(outputPath);
    QVERIFY(outputAfterInvalidOverwrite.open(QIODevice::ReadOnly));
    QCOMPARE(outputAfterInvalidOverwrite.readAll(), outputBytesBeforeInvalidOverwrite);
    outputAfterInvalidOverwrite.close();

    // A valid overwrite stages and verifies first, then preserves a verified
    // backup of the prior copy before atomically replacing it.
    sc2dh::decor::DecorOptimizedMapRequest overwriteRequest = request;
    overwriteRequest.overwriteExisting = true;
    const sc2dh::decor::DecorOptimizedMapResult overwriteResult =
        sc2dh::decor::DecorationMapCopyService().createOptimizedCopy(overwriteRequest);
    QVERIFY2(overwriteResult.success, qPrintable(overwriteResult.error));
    QVERIFY(!overwriteResult.previousOutputBackupPath.isEmpty());
    QVERIFY(QFileInfo::exists(overwriteResult.previousOutputBackupPath));

    Sc2Archive original;
    QVERIFY2(original.load(sourcePath, &error), qPrintable(error));
    QByteArray originalObjects;
    QVERIFY2(original.readEntry(QStringLiteral("Objects"), &originalObjects, &error), qPrintable(error));
    QVERIFY(QString::fromUtf8(originalObjects).contains(QStringLiteral("ReferencedVisual")));
    QVERIFY(QString::fromUtf8(originalObjects).contains(QStringLiteral("FreeVisual")));
    QVERIFY(QString::fromUtf8(originalObjects).contains(QStringLiteral("StaticBlock")));
    QVERIFY(QString::fromUtf8(originalObjects).contains(QStringLiteral("ManualRight")));
    QVERIFY(QString::fromUtf8(originalObjects).contains(QStringLiteral("KeepStatic")));
    QVERIFY(QString::fromUtf8(originalObjects).contains(QStringLiteral("FootprintFromData")));

    Sc2Archive optimized;
    QVERIFY2(optimized.load(outputPath, &error), qPrintable(error));
    QByteArray optimizedObjects;
    QVERIFY2(optimized.readEntry(QStringLiteral("Objects"), &optimizedObjects, &error), qPrintable(error));
    const QString optimizedObjectsText = QString::fromUtf8(optimizedObjects);
    QVERIFY(optimizedObjectsText.contains(QStringLiteral("ReferencedVisual")));
    QVERIFY(!optimizedObjectsText.contains(QStringLiteral("FreeVisual")));
    QVERIFY(optimizedObjectsText.contains(QStringLiteral("StaticBlock")));
    QVERIFY(!optimizedObjectsText.contains(QStringLiteral("ManualRight")));
    QVERIFY(optimizedObjectsText.contains(QStringLiteral("KeepStatic")));
    QVERIFY(optimizedObjectsText.contains(QStringLiteral("FootprintFromData")));

    QByteArray optimizedMapScript;
    QVERIFY2(optimized.readEntry(QStringLiteral("MapScript.galaxy"), &optimizedMapScript, &error), qPrintable(error));
    const QString mapScriptText = QString::fromUtf8(optimizedMapScript);
    QCOMPARE(mapScriptText.count(QStringLiteral("include \"scripts/sc2dh_decor_opt\"")), 1);
    QCOMPARE(mapScriptText.count(QStringLiteral("DecorOpt_Init();")), 1);
    QVERIFY(mapScriptText.contains(QStringLiteral("include \"TriggerLibs/NativeLib\"")));
    QVERIFY(!mapScriptText.contains(QStringLiteral("DecorOpt_CreateZone(1);")));

    QByteArray runtime;
    QVERIFY2(optimized.readEntry(QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), &runtime, &error), qPrintable(error));
    const QString runtimeText = QString::fromUtf8(runtime);
    QVERIFY(runtimeText.contains(QStringLiteral("void Create_NAME_OUT_FUNK_1()")));
    QVERIFY(runtimeText.contains(QStringLiteral("void Create_NAME_OUT_FUNK_2()")));
    QVERIFY(runtimeText.contains(QStringLiteral("DecorOpt_CreateZone")));
    QVERIFY(runtimeText.contains(QStringLiteral("RockVisual")));
    QVERIFY(runtimeText.contains(QStringLiteral("CrystalVisual")));
    QVERIFY(!runtimeText.contains(QStringLiteral("ReferencedVisual")));
    QVERIFY(!runtimeText.contains(QStringLiteral("StaticBlock")));
    QVERIFY(!runtimeText.contains(QStringLiteral("GrassVisual")));
    QVERIFY(!runtimeText.contains(QStringLiteral("BridgeVisual")));
    QByteArray restoreManifest;
    QVERIFY2(optimized.readEntry(QStringLiteral("sc2dh/decor_restore_v1.json"), &restoreManifest, &error), qPrintable(error));
    QVERIFY(!restoreManifest.isEmpty());
    const QString restoredPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("RestoredDecor.SC2Map"));
    const auto restored = sc2dh::decor::DecorationMapCopyService().restoreOptimizedCopy({outputPath, restoredPath});
    QVERIFY2(restored.success, qPrintable(restored.error));
    QCOMPARE(restored.restoredDoodads, result.removedDoodads);
    QCOMPARE(restored.restoredUnits, result.removedUnits);
    Sc2Archive restoredArchive;
    QVERIFY2(restoredArchive.load(restoredPath, &error), qPrintable(error));
    QByteArray restoredObjects;
    QByteArray restoredScript;
    QByteArray originalScript;
    QVERIFY2(restoredArchive.readEntry(QStringLiteral("Objects"), &restoredObjects, &error), qPrintable(error));
    QVERIFY2(restoredArchive.readEntry(QStringLiteral("MapScript.galaxy"), &restoredScript, &error), qPrintable(error));
    QVERIFY2(original.readEntry(QStringLiteral("MapScript.galaxy"), &originalScript, &error), qPrintable(error));
    QCOMPARE(restoredObjects, originalObjects);
    QCOMPARE(restoredScript, originalScript);
    QVERIFY(!restoredArchive.allEntries().contains(QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), Qt::CaseInsensitive));
    QVERIFY(!restoredArchive.allEntries().contains(QStringLiteral("sc2dh/decor_restore_v1.json"), Qt::CaseInsensitive));
    QVERIFY(!restoredArchive.allEntries().contains(QStringLiteral("Base.SC2Data/GameData/ActorData.xml"), Qt::CaseInsensitive));

    const QString tamperedPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("EditedGalaxy.SC2Map"));
    QVERIFY2(optimized.saveCopy(tamperedPath,
                                {{QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), runtime + QByteArrayLiteral("// edited\n")}},
                                {}, &error), qPrintable(error));
    const QString refusedPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("RefusedRestore.SC2Map"));
    const auto refused = sc2dh::decor::DecorationMapCopyService().restoreOptimizedCopy({tamperedPath, refusedPath});
    QVERIFY(!refused.success);
    QVERIFY(!QFileInfo::exists(refusedPath));

    // Existing map data survives both profile insertion and exact restoration.
    const QString catalogEntry = QStringLiteral("Base.SC2Data/GameData/ActorData.xml");
    const QByteArray originalCatalog = QByteArrayLiteral(
        "<?xml version=\"1.0\"?>\n<Catalog><!-- map data -->\n"
        "<CActorDoodad id=\"TreeVisual\"><On Terms=\"ActorCreation\" Send=\"AnimPlay Stand Stand\"/></CActorDoodad>\n"
        "</Catalog>\n");
    const QString catalogSourcePath = QDir(dir.path()).absoluteFilePath(QStringLiteral("SourceWithCatalog.SC2Map"));
    QVERIFY2(original.saveCopy(catalogSourcePath, {{catalogEntry, originalCatalog}}, {}, &error), qPrintable(error));
    auto catalogRequest = request;
    catalogRequest.sourceArchivePath = catalogSourcePath;
    catalogRequest.outputArchivePath = QDir(dir.path()).absoluteFilePath(QStringLiteral("ConvertedWithCatalog.SC2Map"));
    const auto catalogResult = sc2dh::decor::DecorationMapCopyService().createOptimizedCopy(catalogRequest);
    QVERIFY2(catalogResult.success, qPrintable(catalogResult.error));
    const QString catalogRestoredPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("RestoredWithCatalog.SC2Map"));
    const auto catalogRestored = sc2dh::decor::DecorationMapCopyService().restoreOptimizedCopy(
        {catalogRequest.outputArchivePath, catalogRestoredPath});
    QVERIFY2(catalogRestored.success, qPrintable(catalogRestored.error));
    Sc2Archive catalogArchive;
    QVERIFY2(catalogArchive.load(catalogRestoredPath, &error), qPrintable(error));
    QByteArray restoredCatalog;
    QVERIFY2(catalogArchive.readEntry(catalogEntry, &restoredCatalog, &error), qPrintable(error));
    QCOMPARE(restoredCatalog, originalCatalog);
    QVERIFY2(catalogArchive.load(catalogRequest.outputArchivePath, &error), qPrintable(error));
    QByteArray exportedCatalog;
    QVERIFY2(catalogArchive.readEntry(catalogEntry, &exportedCatalog, &error), qPrintable(error));
    const QString editedCatalogPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("EditedCatalog.SC2Map"));
    QVERIFY2(catalogArchive.saveCopy(editedCatalogPath, {{catalogEntry, exportedCatalog + QByteArrayLiteral("<!-- edited -->")}},
                                    {}, &error), qPrintable(error));
    const QString catalogRefusedPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("RefusedCatalogRestore.SC2Map"));
    const auto catalogRefused = sc2dh::decor::DecorationMapCopyService().restoreOptimizedCopy(
        {editedCatalogPath, catalogRefusedPath});
    QVERIFY(!catalogRefused.success);
    QVERIFY(catalogRefused.error.contains(QStringLiteral("ActorData.xml changed")));
    QVERIFY(!QFileInfo::exists(catalogRefusedPath));
    for (const QString &name : QDir(dir.path()).entryList(QDir::Files)) {
        QVERIFY2(!name.contains(QStringLiteral(".sc2dh-stage-"))
                     && !name.endsWith(QStringLiteral(".compact")),
                 qPrintable(QStringLiteral("Decoration staging helper was not cleaned: %1").arg(name)));
    }
#endif
}

void CoreTests::decorationCliCreatesOptimizedArchiveAndReport()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive writer is unavailable.");
#else
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString sourcePath = QDir(dir.path()).absoluteFilePath(QStringLiteral("CliDecorSource.SC2Map"));
    const QString outputPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("CliDecorOptimized.SC2Map"));
    const QString zonesPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("zones.json"));
    const QString reportPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("decor_report.json"));
    const QByteArray objects = QByteArrayLiteral(
        "ObjectDoodad { Id = 61 Name = \"LeftFree\" Type = \"TreeVisual\" Position = (10, 10, 0) }\n"
        "ObjectDoodad { Id = 62 Name = \"RightFree\" Type = \"RockVisual\" Position = (110, 10, 0) }\n"
        "ObjectDoodad { Id = 63 Name = \"StaticBlock\" Type = \"PathingBlocker\" Position = (11, 11, 0) Flags = \"Pathing\" }\n");
    QString error;
    QVERIFY2(createTestMpqArchive(sourcePath,
                                  {
                                      {QStringLiteral("Objects"), objects},
                                      {QStringLiteral("MapScript.galaxy"), QByteArrayLiteral("include \"TriggerLibs/NativeLib\"\nvoid InitMap() {\n}\n")},
                                      {QStringLiteral("Regions"), QByteArrayLiteral(
                                           "<Regions>"
                                           "<region id=\"1\"><name value=\"Left\"/><shape type=\"rect\"><quad value=\"0,0,50,50\"/></shape></region>"
                                           "<region id=\"2\"><name value=\"Right\"/><shape type=\"rect\"><quad value=\"100,0,150,50\"/></shape></region>"
                                           "</Regions>")},
                                      {QStringLiteral("Base.SC2Data/GameData/UnitData.xml"), QByteArrayLiteral("<Catalog/>")}
                                  },
                                  &error),
             qPrintable(error));
    QVERIFY(writeTextFile(zonesPath, QByteArrayLiteral(
        "["
        "{\"id\":1,\"name\":\"Left\",\"xMin\":0,\"yMin\":0,\"xMax\":50,\"yMax\":50},"
        "{\"id\":2,\"name\":\"Right\",\"xMin\":100,\"yMin\":0,\"xMax\":150,\"yMax\":50}"
        "]")));

    QString cliPath = QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(QStringLiteral("SC2DecorOptimizeMap.exe"));
    if (!QFileInfo::exists(cliPath))
        cliPath = QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(QStringLiteral("SC2DecorOptimizeMap"));
    QVERIFY2(QFileInfo::exists(cliPath), qPrintable(QStringLiteral("Missing CLI executable: %1").arg(cliPath)));

    QProcess process;
    process.setProgram(cliPath);
    process.setArguments({
        sourcePath,
        outputPath,
        QStringLiteral("--zones"),
        zonesPath,
        QStringLiteral("--report"),
        reportPath,
        QStringLiteral("--overwrite")
    });
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start();
    QVERIFY2(process.waitForStarted(5000), qPrintable(process.errorString()));
    QVERIFY2(process.waitForFinished(60000), qPrintable(process.errorString()));
    const QString output = QString::fromUtf8(process.readAll());
    QVERIFY2(process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0,
             qPrintable(output));

    QFile reportFile(reportPath);
    QVERIFY(reportFile.open(QIODevice::ReadOnly));
    const QJsonDocument reportJson = QJsonDocument::fromJson(reportFile.readAll());
    QVERIFY(reportJson.isObject());
    QCOMPARE(reportJson.object().value(QStringLiteral("removedDoodads")).toInt(), 2);
    QCOMPARE(reportJson.object().value(QStringLiteral("zones")).toArray().size(), 2);

    Sc2Archive optimized;
    QVERIFY2(optimized.load(outputPath, &error), qPrintable(error));
    QByteArray optimizedObjects;
    QVERIFY2(optimized.readEntry(QStringLiteral("Objects"), &optimizedObjects, &error), qPrintable(error));
    const QString optimizedObjectsText = QString::fromUtf8(optimizedObjects);
    QVERIFY(!optimizedObjectsText.contains(QStringLiteral("LeftFree")));
    QVERIFY(!optimizedObjectsText.contains(QStringLiteral("RightFree")));
    QVERIFY(optimizedObjectsText.contains(QStringLiteral("StaticBlock")));

    QByteArray optimizedMapScript;
    QVERIFY2(optimized.readEntry(QStringLiteral("MapScript.galaxy"), &optimizedMapScript, &error), qPrintable(error));
    const QString mapScriptText = QString::fromUtf8(optimizedMapScript);
    QCOMPARE(mapScriptText.count(QStringLiteral("DecorOpt_Init();")), 1);
    QVERIFY(!mapScriptText.contains(QStringLiteral("DecorOpt_CreateZone(1);")));
    QVERIFY(!mapScriptText.contains(QStringLiteral("NAME_OUT_FUNK_1();")));

    QByteArray runtime;
    QVERIFY2(optimized.readEntry(QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), &runtime, &error), qPrintable(error));
    const QString runtimeText = QString::fromUtf8(runtime);
    QVERIFY(runtimeText.contains(QStringLiteral("void Create_Game_area_1()")));
    QVERIFY(runtimeText.contains(QStringLiteral("void Create_Game_area_2()")));
    QVERIFY(runtimeText.contains(QStringLiteral("if (DecorOpt_Loaded[1]) { DecorOpt_ShowZone(1); return; }")));
    QVERIFY(runtimeText.contains(QStringLiteral("if (DecorOpt_Loaded[2]) { DecorOpt_ShowZone(2); return; }")));

    // Standalone export must leave the source archive and GUI data untouched.
    const auto readFileBytes = [](const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
    };
    const QByteArray sourceBeforeStandalone = readFileBytes(sourcePath);
    const QString galaxyPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("Standalone.galaxy"));
    QProcess standalone;
    standalone.setProgram(cliPath);
    standalone.setArguments({sourcePath, galaxyPath, QStringLiteral("--zones"), zonesPath,
                             QStringLiteral("--galaxy-only"), QStringLiteral("--entry-name"), QStringLiteral("1:Map_1"),
                             QStringLiteral("--entry-name"), QStringLiteral("2:Map_2")});
    standalone.setProcessChannelMode(QProcess::MergedChannels);
    standalone.start();
    QVERIFY(standalone.waitForStarted(5000));
    QVERIFY(standalone.waitForFinished(60000));
    const QByteArray standaloneOutput = standalone.readAll();
    QVERIFY2(standalone.exitCode() == 0, standaloneOutput.constData());
    const auto standaloneReport = QJsonDocument::fromJson(standaloneOutput).object();
    QCOMPARE(standaloneReport.value(QStringLiteral("mode")).toString(), QStringLiteral("galaxy-only"));
    QVERIFY(!standaloneReport.value(QStringLiteral("guiTriggersWritten")).toBool());
    QCOMPARE(readFileBytes(sourcePath), sourceBeforeStandalone);
    const QByteArray standaloneGalaxy = readFileBytes(galaxyPath);
    QVERIFY(standaloneGalaxy.contains("void Create_Map_1()"));
    QVERIFY(standaloneGalaxy.contains("void Create_Map_2()"));
    QVERIFY(standaloneGalaxy.contains("// SC2DH identities v2"));
    QVERIFY(!standaloneGalaxy.contains("TriggerCreate("));
    QVERIFY(QFileInfo::exists(QDir(dir.path()).absoluteFilePath(QStringLiteral("Standalone.ActorData.xml"))));
    QVERIFY(QFileInfo::exists(QDir(dir.path()).absoluteFilePath(QStringLiteral("Standalone.Preload.xml"))));
    QVERIFY(!QFileInfo::exists(QDir(dir.path()).absoluteFilePath(QStringLiteral("Standalone.import.xml"))));
    QVERIFY(!QFileInfo::exists(QDir(dir.path()).absoluteFilePath(QStringLiteral("Standalone.restore.json"))));

    const QString backedGalaxyPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("WithBackup.galaxy"));
    standalone.setArguments({sourcePath, backedGalaxyPath, QStringLiteral("--zones"), zonesPath,
                            QStringLiteral("--galaxy-only"), QStringLiteral("--restore-sidecars")});
    standalone.start();
    QVERIFY(standalone.waitForStarted(5000));
    QVERIFY(standalone.waitForFinished(60000));
    QCOMPARE(standalone.exitCode(), 0);
    QVERIFY(!readFileBytes(backedGalaxyPath).contains("// SC2DH"));
    QVERIFY(QFileInfo::exists(QDir(dir.path()).absoluteFilePath(QStringLiteral("WithBackup.import.xml"))));
    QVERIFY(QFileInfo::exists(QDir(dir.path()).absoluteFilePath(QStringLiteral("WithBackup.restore.json"))));
    QCOMPARE(readFileBytes(sourcePath), sourceBeforeStandalone);

    const QString visibilityOutputPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("CliDecorVisibility.SC2Map"));
    const QString visibilityReportPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("decor_visibility_report.json"));
    QProcess visibilityProcess;
    visibilityProcess.setProgram(cliPath);
    visibilityProcess.setArguments({
        sourcePath,
        visibilityOutputPath,
        QStringLiteral("--map-regions"),
        QStringLiteral("--visibility-only"),
        QStringLiteral("--prefix"),
        QStringLiteral("KSPDecor"),
        QStringLiteral("--report"),
        visibilityReportPath,
    });
    visibilityProcess.setProcessChannelMode(QProcess::MergedChannels);
    visibilityProcess.start();
    QVERIFY2(visibilityProcess.waitForStarted(5000), qPrintable(visibilityProcess.errorString()));
    QVERIFY2(visibilityProcess.waitForFinished(60000), qPrintable(visibilityProcess.errorString()));
    const QString visibilityOutput = QString::fromUtf8(visibilityProcess.readAll());
    QVERIFY2(visibilityProcess.exitStatus() == QProcess::NormalExit && visibilityProcess.exitCode() == 0,
             qPrintable(visibilityOutput));

    QFile visibilityReportFile(visibilityReportPath);
    QVERIFY(visibilityReportFile.open(QIODevice::ReadOnly));
    const QJsonDocument visibilityReportJson = QJsonDocument::fromJson(visibilityReportFile.readAll());
    QVERIFY(visibilityReportJson.isObject());
    QCOMPARE(visibilityReportJson.object().value(QStringLiteral("mode")).toString(), QStringLiteral("visibility-only"));
    QCOMPARE(visibilityReportJson.object().value(QStringLiteral("removedDoodads")).toInt(), 0);
    QCOMPARE(visibilityReportJson.object().value(QStringLiteral("visibilityControlledDoodads")).toInt(), 2);
    QVERIFY(visibilityReportJson.object().value(QStringLiteral("objectsPreserved")).toBool());

    Sc2Archive visibilityOptimized;
    QVERIFY2(visibilityOptimized.load(visibilityOutputPath, &error), qPrintable(error));
    QByteArray visibilityObjects;
    QVERIFY2(visibilityOptimized.readEntry(QStringLiteral("Objects"), &visibilityObjects, &error), qPrintable(error));
    QCOMPARE(visibilityObjects, objects);
    QByteArray visibilityRuntime;
    QVERIFY2(visibilityOptimized.readEntry(QStringLiteral("scripts/sc2dh_decor_opt.galaxy"), &visibilityRuntime, &error),
             qPrintable(error));
    const QString visibilityRuntimeText = QString::fromUtf8(visibilityRuntime);
    QVERIFY(visibilityRuntimeText.contains(QStringLiteral("void KSPDecor_Hide_1()")));
    QVERIFY(visibilityRuntimeText.contains(QStringLiteral("void KSPDecor_Restore_2()")));
    QVERIFY(visibilityRuntimeText.contains(QStringLiteral("DoodadFromId(61)")));
    QVERIFY(visibilityRuntimeText.contains(QStringLiteral("DoodadFromId(62)")));
    QVERIFY(!visibilityRuntimeText.contains(QStringLiteral("DoodadFromId(63)")));
#endif
}

void CoreTests::deepCleanupReportsSemanticDuplicateReview()
{
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("GameData")));
    const QString xmlPath = QDir(dir.path()).absoluteFilePath(QStringLiteral("GameData/EffectData.xml"));
    QVERIFY(writeTextFile(xmlPath, QByteArrayLiteral(
        "<Catalog>"
        "<CEffectDamage id=\"DamageA\"><Amount value=\"10\"/><Name value=\"A\"/></CEffectDamage>"
        "<CEffectDamage id=\"DamageB\"><Amount value=\"10\"/><Name value=\"B\"/></CEffectDamage>"
        "</Catalog>")));

    FolderAnalyzer analyzer;
    AnalysisResult analysis;
    QString error;
    QVERIFY2(analyzer.analyzeFolder(dir.path(), {}, &analysis, &error), qPrintable(error));

    bool found = false;
    for (const DeepCleanupCandidate &candidate : analysis.deepCleanupCandidates) {
        if (candidate.kind == DeepCleanupKind::NearDuplicateObject) {
            found = true;
            QCOMPARE(candidate.action, DeepCleanupAction::ReportOnly);
            QCOMPARE(candidate.state, CandidateState::Risky);
        }
    }
    QVERIFY(found);
}

void CoreTests::objectFileFilterUsesFullSourcePath()
{
    ObjectTableModel model;
    ObjectFilterProxyModel proxy;
    proxy.setSourceModel(&model);

    DataNode modelNode;
    modelNode.id = QStringLiteral("MarineModel");
    modelNode.sourceFile = QStringLiteral("Base.SC2Data/GameData/ModelData.xml");
    DataNode unitNode;
    unitNode.id = QStringLiteral("Marine");
    unitNode.sourceFile = QStringLiteral("Base.SC2Data/GameData/UnitData.xml");
    model.setNodes({modelNode, unitNode});

    proxy.setSourceFileFilter(QStringLiteral("Base.SC2Data/GameData/ModelData.xml"));
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.index(0, ObjectTableModel::IdColumn).data().toString(), QStringLiteral("MarineModel"));
}

void CoreTests::folderScanAndAnalysis()
{
    qInfo("folderScanAndAnalysis");
    QTemporaryDir tempDir;
    QVERIFY2(tempDir.isValid(), "Temporary directory creation failed");

    QString rootFolder;
    QVERIFY2(createSampleFolder(&tempDir, &rootFolder), "Failed to create sample folder");

    FolderAnalyzer analyzer;
    AnalysisResult result;
    QString errorMessage;
    QVERIFY2(analyzer.analyzeFolder(rootFolder, QSet<QString>{}, &result, &errorMessage), qPrintable(errorMessage));

    QCOMPARE(result.totalFilesScanned(), 4);
    QCOMPARE(result.totalXmlFiles(), 3);
    QCOMPARE(result.totalDataNodes(), 5);
    QCOMPARE(result.parseErrors.size(), 0);
    QVERIFY(!result.analysisReportText.isEmpty());
    QVERIFY(result.analysisReportText.contains(QStringLiteral("Duplicate ID groups")));
}

void CoreTests::xmlParseAndLookup()
{
    qInfo("xmlParseAndLookup");
    XmlLoader loader;
    QVector<DataNode> nodes;
    const QByteArray xml = R"xml(
<Root>
  <Entries>
    <CUnit id="TestUnit">
      <Name value="Marine"/>
    </CUnit>
  </Entries>
</Root>
)xml";

    QString errorMessage;
    QVERIFY2(loader.extractNodes(QStringLiteral("GameData/Test.xml"), xml, &nodes, &errorMessage), qPrintable(errorMessage));
    QCOMPARE(nodes.size(), 1);
    QCOMPARE(nodes.front().id, QStringLiteral("TestUnit"));
    QCOMPARE(nodes.front().parentNode, QStringLiteral("Entries"));
    QCOMPARE(nodes.front().originalLocation, QStringLiteral("/Root[1]/Entries[1]/CUnit[1]"));
    QVERIFY(nodes.front().lineNumber > 0);

    const std::optional<int> index =
        loader.findNodeIndexByFileAndId(nodes, QStringLiteral("GameData/Test.xml"), QStringLiteral("TestUnit"));
    QVERIFY(index.has_value());
    QCOMPARE(*index, 0);
}

void CoreTests::duplicateIdDetection()
{
    qInfo("duplicateIdDetection");
    QTemporaryDir tempDir;
    QVERIFY2(tempDir.isValid(), "Temporary directory creation failed");

    QString rootFolder;
    QVERIFY2(createSampleFolder(&tempDir, &rootFolder), "Failed to create sample folder");

    FolderAnalyzer analyzer;
    AnalysisResult result;
    QString errorMessage;
    QVERIFY2(analyzer.analyzeFolder(rootFolder, QSet<QString>{}, &result, &errorMessage), qPrintable(errorMessage));

    bool foundLocalDup = false;
    for (const DuplicateIdGroup &group : result.duplicateIdGroups) {
        if (group.id == QStringLiteral("LocalDup")) {
            foundLocalDup = true;
            QVERIFY(group.sameFile);
            QVERIFY(!group.crossFile);
            QCOMPARE(group.nodeIndices.size(), 2);
        }
    }

    QVERIFY(foundLocalDup);
    for (const DataNode &node : result.nodes) {
        if (node.id == QStringLiteral("UnitA") || node.id == QStringLiteral("UnitB")) {
            QVERIFY(!node.duplicateId);
        }
    }
}

void CoreTests::duplicateContentDetection()
{
    qInfo("duplicateContentDetection");
    QTemporaryDir tempDir;
    QVERIFY2(tempDir.isValid(), "Temporary directory creation failed");

    QString rootFolder;
    QVERIFY2(createSampleFolder(&tempDir, &rootFolder), "Failed to create sample folder");

    FolderAnalyzer analyzer;
    AnalysisResult result;
    QString errorMessage;
    QVERIFY2(analyzer.analyzeFolder(rootFolder, QSet<QString>{}, &result, &errorMessage), qPrintable(errorMessage));

    bool foundDifferentIds = false;
    for (const DuplicateContentGroup &group : result.duplicateContentGroups) {
        QSet<QString> ids;
        for (int index : group.nodeIndices) {
            ids.insert(result.nodes[index].id);
        }
        if (ids.contains(QStringLiteral("UnitA")) && ids.contains(QStringLiteral("UnitB"))) {
            foundDifferentIds = true;
            QCOMPARE(group.elementName, QStringLiteral("CUnit"));
            QVERIFY(group.nodeIndices.size() >= 2);
            for (int index : group.nodeIndices) {
                QCOMPARE(result.nodes[index].elementName, QStringLiteral("CUnit"));
            }
        }
    }

    QVERIFY(foundDifferentIds);
}

void CoreTests::duplicateBodyRequiresSameTypeAndExactNestedBody()
{
    XmlLoader loader;
    QVector<DataNode> nodes;
    QString errorMessage;
    const QByteArray xml = R"xml(
<Catalog>
  <CUnit id="UnitA"><Link id="NestedA"/></CUnit>
  <CUnit id="UnitB"><Link id="NestedB"/></CUnit>
  <CUnit id="UnitC"><Value value="1"/></CUnit>
  <CUnit id="UnitD"><Value value="1"/></CUnit>
  <CActor id="ActorA"><Value value="1"/></CActor>
</Catalog>)xml";
    QVERIFY2(loader.extractNodes(QStringLiteral("GameData/Test.xml"), xml, &nodes, &errorMessage),
             qPrintable(errorMessage));

    const auto findNode = [&nodes](const QString &id) -> const DataNode * {
        for (const DataNode &node : nodes) {
            if (node.id == id) {
                return &node;
            }
        }
        return nullptr;
    };

    const DataNode *unitA = findNode(QStringLiteral("UnitA"));
    const DataNode *unitB = findNode(QStringLiteral("UnitB"));
    const DataNode *unitC = findNode(QStringLiteral("UnitC"));
    const DataNode *unitD = findNode(QStringLiteral("UnitD"));
    const DataNode *actorA = findNode(QStringLiteral("ActorA"));
    QVERIFY(unitA && unitB && unitC && unitD && actorA);
    QVERIFY(unitA->contentHash != unitB->contentHash);
    QCOMPARE(unitC->contentHash, unitD->contentHash);
    QVERIFY(unitC->contentHash != actorA->contentHash);
    QVERIFY(unitC->elementName != actorA->elementName);
}

void CoreTests::backupCreation()
{
    qInfo("backupCreation");
    QTemporaryDir tempDir;
    QVERIFY2(tempDir.isValid(), "Temporary directory creation failed");

    QString rootFolder;
    QVERIFY2(createSampleFolder(&tempDir, &rootFolder), "Failed to create sample folder");

    BackupManager backupManager;
    QString backupFolder;
    QString errorMessage;
    const QStringList filesToCopy = {
        QStringLiteral("GameData/A.xml"),
        QStringLiteral("GameData/B.xml")
    };

    QVERIFY2(backupManager.createFolderBackup(rootFolder,
                                              filesToCopy,
                                              QStringLiteral("analysis"),
                                              QStringLiteral("planned"),
                                              &backupFolder,
                                              &errorMessage),
             qPrintable(errorMessage));

    QVERIFY(QFileInfo(backupFolder).exists());
    QVERIFY(QFileInfo(backupFolder).fileName().startsWith(QStringLiteral("backup_")));
    QVERIFY(QFile::exists(QDir(backupFolder).absoluteFilePath(QStringLiteral("GameData/A.xml"))));
    QVERIFY(QFile::exists(QDir(backupFolder).absoluteFilePath(QStringLiteral("GameData/B.xml"))));
    QVERIFY(!QFile::exists(QDir(backupFolder).absoluteFilePath(QStringLiteral("analysis_report.txt"))));
    QVERIFY(!QFile::exists(QDir(backupFolder).absoluteFilePath(QStringLiteral("planned_changes_report.txt"))));
}

void CoreTests::folderTransactionRollsBackOnValidationFailure()
{
    QTemporaryDir tempDir;
    QVERIFY2(tempDir.isValid(), "Temporary directory creation failed");

    const QString root = tempDir.path();
    QVERIFY(QDir(root).mkpath(QStringLiteral("GameData")));
    const QString firstPath = QDir(root).absoluteFilePath(QStringLiteral("GameData/First.xml"));
    const QString removedPath = QDir(root).absoluteFilePath(QStringLiteral("GameData/Removed.xml"));
    const QString newPath = QDir(root).absoluteFilePath(QStringLiteral("GameData/New.xml"));
    const QByteArray firstOriginal = QByteArrayLiteral("<Catalog><CUnit id=\"Original\"/></Catalog>");
    const QByteArray removedOriginal = QByteArrayLiteral("<Catalog><CUnit id=\"KeepAfterRollback\"/></Catalog>");
    QVERIFY(writeTextFile(firstPath, firstOriginal));
    QVERIFY(writeTextFile(removedPath, removedOriginal));

    const QVector<TransactionalFileChange> changes{
        {QStringLiteral("GameData/First.xml"), QByteArrayLiteral("<Catalog><CUnit id=\"Changed\"/></Catalog>"), false},
        {QStringLiteral("GameData/Removed.xml"), {}, true},
        {QStringLiteral("GameData/New.xml"), QByteArrayLiteral("<Catalog><CUnit id=\"New\"/></Catalog>"), false}
    };
    const FolderSaveTransactionResult result = BackupManager().applyFolderTransaction(
        root,
        changes,
        QStringLiteral("analysis"),
        QStringLiteral("planned"),
        {},
        [](QString *errorMessage) {
            if (errorMessage)
                *errorMessage = QStringLiteral("Injected post-commit validation failure.");
            return false;
        });

    QVERIFY(!result.success);
    QCOMPARE(result.errorCode, OperationErrorCode::ValidationFailed);
    QVERIFY(result.rollbackAttempted);
    QVERIFY2(result.originalStateVerified, qPrintable(result.error));
    QFile first(firstPath);
    QVERIFY(first.open(QIODevice::ReadOnly));
    QCOMPARE(first.readAll(), firstOriginal);
    QFile removed(removedPath);
    QVERIFY(removed.open(QIODevice::ReadOnly));
    QCOMPARE(removed.readAll(), removedOriginal);
    QVERIFY(!QFileInfo::exists(newPath));
    QVERIFY(QFileInfo::exists(QDir(result.backupFolder).absoluteFilePath(QStringLiteral("GameData/First.xml"))));
    QVERIFY(QFileInfo::exists(QDir(result.backupFolder).absoluteFilePath(QStringLiteral("GameData/Removed.xml"))));
}

void CoreTests::folderTransactionRejectsStaleSettingsBeforeBackup()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString sourcePath = QDir(dir.path()).filePath(QStringLiteral("UnitData.xml"));
    const QByteArray original = QByteArrayLiteral("<Catalog><CUnit id=\"Original\"/></Catalog>");
    QVERIFY(writeTextFile(sourcePath, original));

    const auto transaction = BackupManager().applyFolderTransaction(
        dir.path(),
        {{QStringLiteral("UnitData.xml"), QByteArrayLiteral("<Catalog><CUnit id=\"Changed\"/></Catalog>"), false}},
        QStringLiteral("analysis"), QStringLiteral("planned"), {}, {}, {}, {},
        QByteArrayLiteral("stale-settings"));
    QVERIFY(!transaction.success);
    QCOMPARE(transaction.errorCode, OperationErrorCode::SourceChanged);
    QVERIFY(transaction.backupFolder.isEmpty());
    QFile source(sourcePath);
    QVERIFY(source.open(QIODevice::ReadOnly));
    QCOMPARE(source.readAll(), original);
}

void CoreTests::folderTransactionSerializesSameRootWriters()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString firstPath = QDir(dir.path()).filePath(QStringLiteral("First.xml"));
    const QString secondPath = QDir(dir.path()).filePath(QStringLiteral("Second.xml"));
    QVERIFY(writeTextFile(firstPath, QByteArrayLiteral("first original")));
    QVERIFY(writeTextFile(secondPath, QByteArrayLiteral("second original")));

    FolderSaveTransactionResult competing;
    const auto outer = BackupManager().applyFolderTransaction(
        dir.path(), {{QStringLiteral("First.xml"), QByteArrayLiteral("first changed"), false}},
        QStringLiteral("analysis"), QStringLiteral("planned"),
        [&](const QString &, QString *) {
            competing = BackupManager().applyFolderTransaction(
                dir.path(), {{QStringLiteral("Second.xml"), QByteArrayLiteral("second changed"), false}},
                QStringLiteral("analysis"), QStringLiteral("planned"));
            return true;
        });
    QVERIFY2(outer.success, qPrintable(outer.error));
    QVERIFY(!competing.success);
    QCOMPARE(competing.errorCode, OperationErrorCode::SourceChanged);
    QVERIFY(competing.backupFolder.isEmpty());
    QFile second(secondPath);
    QVERIFY(second.open(QIODevice::ReadOnly));
    QCOMPARE(second.readAll(), QByteArrayLiteral("second original"));
    second.close();

    const auto retry = BackupManager().applyFolderTransaction(
        dir.path(), {{QStringLiteral("Second.xml"), QByteArrayLiteral("second changed"), false}},
        QStringLiteral("analysis"), QStringLiteral("planned"));
    QVERIFY2(retry.success, qPrintable(retry.error));
    QVERIFY(second.open(QIODevice::ReadOnly));
    QCOMPARE(second.readAll(), QByteArrayLiteral("second changed"));
}

void CoreTests::folderTransactionRollsBackIfSettingsChangeMidCommit()
{
    // This slot is last: keep its INI settings isolated from the user's profile
    // without changing the setting source of other test cases.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
    QSettings settings;
    settings.setValue(QStringLiteral("backup/enabled"), true);
    settings.sync();
    const QByteArray expected = optimizationSettingsFingerprint();

    const QString firstPath = QDir(dir.path()).filePath(QStringLiteral("First.xml"));
    const QString secondPath = QDir(dir.path()).filePath(QStringLiteral("Second.xml"));
    const QByteArray firstOriginal = QByteArrayLiteral("first original");
    const QByteArray secondOriginal = QByteArrayLiteral("second original");
    QVERIFY(writeTextFile(firstPath, firstOriginal));
    QVERIFY(writeTextFile(secondPath, secondOriginal));
    bool changedSettings = false;
    const auto transaction = BackupManager().applyFolderTransaction(
        dir.path(),
        {{QStringLiteral("First.xml"), QByteArrayLiteral("first changed"), false},
         {QStringLiteral("Second.xml"), QByteArrayLiteral("second changed"), false}},
        QStringLiteral("analysis"), QStringLiteral("planned"), {}, {}, {},
        [&](int index, const QString &) {
            if (index != 0) return;
            settings.setValue(QStringLiteral("backup/enabled"), false);
            settings.sync();
            changedSettings = true;
        }, expected);
    QVERIFY(changedSettings);
    QVERIFY(!transaction.success);
    QCOMPARE(transaction.errorCode, OperationErrorCode::SourceChanged);
    QVERIFY(transaction.rollbackAttempted);
    QVERIFY2(transaction.originalStateVerified, qPrintable(transaction.error));
    QFile first(firstPath), second(secondPath);
    QVERIFY(first.open(QIODevice::ReadOnly));
    QVERIFY(second.open(QIODevice::ReadOnly));
    QCOMPARE(first.readAll(), firstOriginal);
    QCOMPARE(second.readAll(), secondOriginal);
}

void CoreTests::folderTransactionPreservesConcurrentExternalChanges()
{
    for (const bool changeCommitted : {false,true}) {
        QTemporaryDir dir; QVERIFY(dir.isValid());
        const QString first=QDir(dir.path()).filePath(QStringLiteral("First.xml"));
        const QString second=QDir(dir.path()).filePath(QStringLiteral("Second.xml"));
        const QByteArray firstOriginal=QByteArrayLiteral("<Catalog><CUnit id=\"First\"/></Catalog>");
        const QByteArray secondOriginal=QByteArrayLiteral("<Catalog><CUnit id=\"Second\"/></Catalog>");
        const QByteArray external=QByteArrayLiteral("<Catalog><CUnit id=\"External\"/></Catalog>");
        QVERIFY(writeTextFile(first,firstOriginal));QVERIFY(writeTextFile(second,secondOriginal));
        bool observerSucceeded=true;
        const FolderSaveTransactionResult result=BackupManager().applyFolderTransaction(
            dir.path(),
            {{QStringLiteral("First.xml"),QByteArrayLiteral("<Catalog><CUnit id=\"OurFirst\"/></Catalog>"),false},
             {QStringLiteral("Second.xml"),QByteArrayLiteral("<Catalog><CUnit id=\"OurSecond\"/></Catalog>"),false}},
            QStringLiteral("analysis"),QStringLiteral("planned"),{}, {},
            changeCommitted ? QStringLiteral("after-first-commit") : QString(),
            [&](int index,const QString &) {
                if(index==0) observerSucceeded=writeTextFile(changeCommitted ? first : second,external);
            });
        QVERIFY(observerSucceeded);
        QVERIFY(!result.success);
        QCOMPARE(result.errorCode,changeCommitted ? OperationErrorCode::AtomicReplaceFailed
                                                  : OperationErrorCode::SourceChanged);
        QVERIFY(result.rollbackAttempted);
        QVERIFY(!result.originalStateVerified);
        QFile firstFile(first);QVERIFY(firstFile.open(QIODevice::ReadOnly));
        QCOMPARE(firstFile.readAll(),changeCommitted ? external : firstOriginal);
        QFile secondFile(second);QVERIFY(secondFile.open(QIODevice::ReadOnly));
        QCOMPARE(secondFile.readAll(),changeCommitted ? secondOriginal : external);
    }
}

void CoreTests::folderTransactionRejectsStaleSourceBeforeCommit()
{
    QTemporaryDir tempDir;
    QVERIFY2(tempDir.isValid(), "Temporary directory creation failed");

    const QString root = tempDir.path();
    QVERIFY(QDir(root).mkpath(QStringLiteral("GameData")));
    const QString sourcePath = QDir(root).absoluteFilePath(QStringLiteral("GameData/Source.xml"));
    const QByteArray original = QByteArrayLiteral("<Catalog><CUnit id=\"Original\"/></Catalog>");
    const QByteArray externallyChanged = QByteArrayLiteral("<Catalog><CUnit id=\"ExternalChange\"/></Catalog>");
    QVERIFY(writeTextFile(sourcePath, original));

    const FolderSaveTransactionResult result = BackupManager().applyFolderTransaction(
        root,
        {{QStringLiteral("GameData/Source.xml"), QByteArrayLiteral("<Catalog><CUnit id=\"OurChange\"/></Catalog>"), false}},
        QStringLiteral("analysis"),
        QStringLiteral("planned"),
        [sourcePath, externallyChanged](const QString &, QString *) {
            return writeTextFile(sourcePath, externallyChanged);
        });

    QVERIFY(!result.success);
    QCOMPARE(result.errorCode, OperationErrorCode::ValidationFailed);
    QVERIFY(result.error.contains(QStringLiteral("Source changed before save commit")));
    QVERIFY(!result.rollbackAttempted);
    QVERIFY(!result.originalStateVerified);
    QFile source(sourcePath);
    QVERIFY(source.open(QIODevice::ReadOnly));
    QCOMPARE(source.readAll(), externallyChanged);
    QFile backup(QDir(result.backupFolder).absoluteFilePath(QStringLiteral("GameData/Source.xml")));
    QVERIFY2(backup.open(QIODevice::ReadOnly), qPrintable(result.error));
    QCOMPARE(backup.readAll(), original);
}

void CoreTests::localizationWidgetTreeRetranslatesAndPreservesDomainValue()
{
    QWidget root;
    auto *staticLabel = new QLabel(QStringLiteral("Static caption"), &root);
    auto *domainLabel = new QLabel(QStringLiteral("No object selected"), &root);
    auto *tabs = new QTabWidget(&root);
    tabs->addTab(new QWidget(tabs), QStringLiteral("Overview"));
    auto *model = new QStandardItemModel(&root);
    model->setHorizontalHeaderLabels({QStringLiteral("Object"), QStringLiteral("Status")});

    sc2dh::app::TranslationManager::captureWidgetTree(&root);
    // Simulate a loaded map after the UI was captured. This value is domain
    // data and therefore must not be translated during a language switch.
    domainLabel->setText(QStringLiteral("Marine"));

    DynamicUiTestTranslator translator;
    qApp->installTranslator(&translator);
    sc2dh::app::TranslationManager::retranslateWidgetTree(&root);
    QCOMPARE(staticLabel->text(), QStringLiteral("Localized caption"));
    QCOMPARE(tabs->tabText(0), QStringLiteral("Localized overview"));
    QCOMPARE(model->headerData(0, Qt::Horizontal).toString(), QStringLiteral("Localized object"));
    QCOMPARE(model->headerData(1, Qt::Horizontal).toString(), QStringLiteral("Localized status"));
    QCOMPARE(domainLabel->text(), QStringLiteral("Marine"));

    DataNode mapNode;
    mapNode.id = QStringLiteral("Marine");
    mapNode.candidateUnused = true;
    ObjectTableModel objectModel;
    objectModel.setNodes({mapNode});
    QCOMPARE(objectModel.headerData(ObjectTableModel::StatusColumn, Qt::Horizontal, Qt::DisplayRole).toString(),
             QStringLiteral("Localized status"));
    QCOMPARE(objectModel.data(objectModel.index(0, ObjectTableModel::StatusColumn)).toString(),
             QStringLiteral("Localized unused candidate"));
    QCOMPARE(objectModel.data(objectModel.index(0, ObjectTableModel::IdColumn)).toString(),
             QStringLiteral("Marine"));

    qApp->removeTranslator(&translator);
    sc2dh::app::TranslationManager::retranslateWidgetTree(&root);
    QCOMPARE(staticLabel->text(), QStringLiteral("Static caption"));
    QCOMPARE(tabs->tabText(0), QStringLiteral("Overview"));
    QCOMPARE(model->headerData(0, Qt::Horizontal).toString(), QStringLiteral("Object"));
    QCOMPARE(model->headerData(1, Qt::Horizontal).toString(), QStringLiteral("Status"));
    QCOMPARE(domainLabel->text(), QStringLiteral("Marine"));
    QCOMPARE(objectModel.headerData(ObjectTableModel::StatusColumn, Qt::Horizontal, Qt::DisplayRole).toString(),
             QStringLiteral("Status"));
    QCOMPARE(objectModel.data(objectModel.index(0, ObjectTableModel::StatusColumn)).toString(),
             QStringLiteral("Unused candidate"));
}

void CoreTests::unusedPageRequiresCurrentPreview()
{
    AnalysisResult analysis;
    DataNode node;
    node.id = QStringLiteral("UnusedUnit");
    node.elementName = QStringLiteral("CUnit");
    analysis.nodes.append(node);
    UnusedCandidateInfo candidate;
    candidate.nodeIndex = 0;
    candidate.state = CandidateState::Safe;
    candidate.usageState = UsageState::Disconnected;
    analysis.unusedCandidates.append(candidate);

    UnusedPage page;
    page.setAnalysisResult(analysis);
    QPushButton *preview = nullptr;
    QPushButton *apply = nullptr;
    for (QPushButton *button : page.findChildren<QPushButton *>()) {
        if (button->text() == QStringLiteral("Preview Deletion")) preview = button;
        if (button->text() == QStringLiteral("Delete Selected Unused Data Objects")) apply = button;
    }
    QVERIFY(preview);
    QVERIFY(apply);
    QVERIFY(!preview->isEnabled());
    QVERIFY(!apply->isEnabled());

    page.selectRows({0});
    QVERIFY(preview->isEnabled());
    QVERIFY(!apply->isEnabled());
    page.setPreviewText(QStringLiteral("Preview ready"), true);
    QVERIFY(apply->isEnabled());
    page.selectRows({});
    QVERIFY(!apply->isEnabled());
    page.selectRows({0});
    QVERIFY(!apply->isEnabled());
    page.setPreviewText(QStringLiteral("Blocked"), false);
    QVERIFY(!apply->isEnabled());
    page.setPreviewText(QStringLiteral("Preview ready"), true);
    QVERIFY(apply->isEnabled());
    page.setAnalysisResult(analysis);
    QVERIFY(!apply->isEnabled());
}

void CoreTests::dryRunGeneration()
{
    qInfo("dryRunGeneration");
    QTemporaryDir tempDir;
    QVERIFY2(tempDir.isValid(), "Temporary directory creation failed");

    QString rootFolder;
    QVERIFY2(createSampleFolder(&tempDir, &rootFolder), "Failed to create sample folder");

    FolderAnalyzer analyzer;
    AnalysisResult result;
    QString errorMessage;
    QVERIFY2(analyzer.analyzeFolder(rootFolder, QSet<QString>{}, &result, &errorMessage), qPrintable(errorMessage));

    QVector<int> selectedRows;
    selectedRows.append(2);
    selectedRows.append(4);

    const QString report = analyzer.buildDryRunReport(result, selectedRows);
    QVERIFY(report.contains(QStringLiteral("Optimization Preview")));
    QVERIFY(report.contains(QStringLiteral("Selected nodes: 2")));
    QVERIFY(report.contains(QStringLiteral("Estimated removed nodes: 2")));
    QVERIFY(report.contains(QStringLiteral("Duplicate rows affected: 0")));
    QVERIFY(report.contains(QStringLiteral("GameData/A.xml")));
    QVERIFY(report.contains(QStringLiteral("GameData/C.xml")));
}

void CoreTests::selectedNodeRemoval()
{
    qInfo("selectedNodeRemoval");
    QTemporaryDir tempDir;
    QVERIFY2(tempDir.isValid(), "Temporary directory creation failed");

    QString rootFolder;
    QVERIFY2(createSampleFolder(&tempDir, &rootFolder), "Failed to create sample folder");

    FolderAnalyzer analyzer;
    AnalysisResult result;
    QString errorMessage;
    QVERIFY2(analyzer.analyzeFolder(rootFolder, QSet<QString>{}, &result, &errorMessage), qPrintable(errorMessage));

    QVector<int> selectedRows;
    selectedRows.append(0);

    QString backupFolder;
    QStringList changedFiles;
    int removedNodes = 0;
    int skippedNodes = 0;
    QVERIFY2(analyzer.applySelectedChanges(result,
                                           selectedRows,
                                           rootFolder,
                                           QSet<QString>{},
                                           &backupFolder,
                                           &errorMessage,
                                           &changedFiles,
                                           &removedNodes,
                                           &skippedNodes),
             qPrintable(errorMessage));

    QCOMPARE(removedNodes, 1);
    QCOMPARE(skippedNodes, 0);
    QCOMPARE(changedFiles.size(), 1);
    QVERIFY(QFileInfo(backupFolder).exists());
    QVERIFY(QFile::exists(QDir(backupFolder).absoluteFilePath(QStringLiteral("GameData/A.xml"))));

    QFile rewritten(QDir(rootFolder).absoluteFilePath(QStringLiteral("GameData/A.xml")));
    QVERIFY2(rewritten.open(QIODevice::ReadOnly), "Failed to open rewritten file");
    const QByteArray rewrittenBytes = rewritten.readAll();
    QVector<DataNode> afterNodes;
    XmlLoader loader;
    QVERIFY2(loader.extractNodes(QStringLiteral("GameData/A.xml"), rewrittenBytes, &afterNodes, &errorMessage), qPrintable(errorMessage));
    QCOMPARE(afterNodes.size(), 2);
    int localDupCount = 0;
    int unitACount = 0;
    for (const DataNode &node : afterNodes) {
        if (node.id == QStringLiteral("LocalDup")) {
            ++localDupCount;
        }
        if (node.id == QStringLiteral("UnitA")) {
            ++unitACount;
        }
    }
    QCOMPARE(localDupCount, 1);
    QCOMPARE(unitACount, 1);
}

void CoreTests::saveFailureSafety()
{
    qInfo("saveFailureSafety");
    QTemporaryDir tempDir;
    QVERIFY2(tempDir.isValid(), "Temporary directory creation failed");

    QString rootFolder;
    QVERIFY2(createSampleFolder(&tempDir, &rootFolder), "Failed to create sample folder");

    const QString targetPath = QDir(rootFolder).absoluteFilePath(QStringLiteral("GameData/A.xml"));
    QFile lockedFile(targetPath);
    QVERIFY2(lockedFile.open(QIODevice::ReadOnly), "Failed to open file before locking");
    lockedFile.close();
    QVERIFY(QFile::setPermissions(targetPath, QFileDevice::ReadOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther));

    QFile originalFile(targetPath);
    QVERIFY2(originalFile.open(QIODevice::ReadOnly), "Failed to open original file");
    const QByteArray beforeBytes = originalFile.readAll();
    originalFile.close();

    FolderAnalyzer analyzer;
    AnalysisResult result;
    QString errorMessage;
    QVERIFY2(analyzer.analyzeFolder(rootFolder, QSet<QString>{}, &result, &errorMessage), qPrintable(errorMessage));

    QVector<int> selectedRows;
    selectedRows.append(0);

    QString backupFolder;
    QStringList changedFiles;
    int removedNodes = 0;
    int skippedNodes = 0;
    const bool success = analyzer.applySelectedChanges(result,
                                                       selectedRows,
                                                       rootFolder,
                                                       QSet<QString>{},
                                                       &backupFolder,
                                                       &errorMessage,
                                                       &changedFiles,
                                                       &removedNodes,
                                                       &skippedNodes);

    QVERIFY(!success);

    QFile afterFile(targetPath);
    QVERIFY2(afterFile.open(QIODevice::ReadOnly), "Failed to reopen original file after failure");
    const QByteArray afterBytes = afterFile.readAll();
    afterFile.close();
    QCOMPARE(afterBytes, beforeBytes);
}

void CoreTests::removeMultipleSameNameSiblingsWithoutIndexShift()
{
    const QByteArray xml = QByteArrayLiteral(
        "<Root><Actor id=\"A\"/><Actor id=\"B\"/><Actor id=\"C\"/><Actor id=\"D\"/></Root>");
    XmlLoader loader;
    QByteArray rewritten;
    QString error;
    QVERIFY2(loader.removeNodesByLocation(xml,
                                          {QStringLiteral("/Root[1]/Actor[2]"),
                                           QStringLiteral("/Root[1]/Actor[4]")},
                                          &rewritten, &error),
             qPrintable(error));
    const QString result = QString::fromUtf8(rewritten);
    QVERIFY(result.contains(QStringLiteral("id=\"A\"")));
    QVERIFY(!result.contains(QStringLiteral("id=\"B\"")));
    QVERIFY(result.contains(QStringLiteral("id=\"C\"")));
    QVERIFY(!result.contains(QStringLiteral("id=\"D\"")));
}

void CoreTests::archiveAnalysis()
{
    qInfo("archiveAnalysis");

    const QString archivePath = qEnvironmentVariableIsSet("SC2DH_TEST_ARCHIVE")
        ? qEnvironmentVariable("SC2DH_TEST_ARCHIVE")
        : QStringLiteral("C:/Users/Vladimir/Downloads/Regenerate_trigger/TriggerCustom/comp/Эпические Битвы с Боссами.SC2Map");
    if (!QFileInfo::exists(archivePath)) {
        QSKIP("Sample archive is not available on this machine.");
    }

    Sc2Archive archive;
    QString errorMessage;
    QVERIFY2(archive.load(archivePath, &errorMessage), qPrintable(errorMessage));
    QVERIFY(archive.totalEntriesCount() > 0);
    QVERIFY(!archive.gameDataXmlEntries().isEmpty());

    QByteArray xmlBytes;
    QVERIFY2(archive.readEntry(archive.gameDataXmlEntries().front(), &xmlBytes, &errorMessage), qPrintable(errorMessage));
    QXmlStreamReader xml(xmlBytes);
    while (!xml.atEnd()) xml.readNext();
    QVERIFY2(!xml.hasError(), qPrintable(xml.errorString()));
}

void CoreTests::archiveRewriteRoundTrip()
{
    const QString sourcePath = qEnvironmentVariableIsSet("SC2DH_TEST_ARCHIVE")
        ? qEnvironmentVariable("SC2DH_TEST_ARCHIVE")
        : QStringLiteral("C:/Users/Vladimir/Downloads/Regenerate_trigger/TriggerCustom/comp/1212_EN.SC2Map");
    if (!QFileInfo::exists(sourcePath)) QSKIP("SC2 archive rewrite fixture is not available.");
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString working = QDir(directory.path()).absoluteFilePath(QStringLiteral("source.SC2Map"));
    const QString output = QDir(directory.path()).absoluteFilePath(QStringLiteral("rewritten.SC2Map"));
    QVERIFY(QFile::copy(sourcePath, working));
    Sc2Archive archive;
    QString error;
    QVERIFY2(archive.load(working, &error), qPrintable(error));
    QByteArray preload;
    QVERIFY2(archive.readEntry(QStringLiteral("Preload.xml"), &preload, &error), qPrintable(error));
    QVERIFY(!preload.isEmpty());
    QVERIFY2(archive.saveCopy(output, {{QStringLiteral("Preload.xml"), preload}}, {}, &error), qPrintable(error));
    Sc2Archive verified;
    QVERIFY2(verified.load(output, &error), qPrintable(error));
    QByteArray roundTrip;
    QVERIFY2(verified.readEntry(QStringLiteral("Preload.xml"), &roundTrip, &error), qPrintable(error));
    QCOMPARE(roundTrip, preload);
    QCOMPARE(verified.totalEntriesCount(), archive.totalEntriesCount());
}

void CoreTests::archiveDataCollectionCreatesFileAndListfile()
{
    const QString sourcePath = qEnvironmentVariableIsSet("SC2DH_TEST_ARCHIVE")
        ? qEnvironmentVariable("SC2DH_TEST_ARCHIVE")
        : QStringLiteral("C:/Users/Vladimir/Downloads/Regenerate_trigger/TriggerCustom/comp/1212_EN.SC2Map");
    if (!QFileInfo::exists(sourcePath)) QSKIP("SC2 archive Data Collection fixture is not available.");
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    Sc2Archive archive;
    QString error;
    QVERIFY2(archive.load(sourcePath, &error), qPrintable(error));
    QByteArray listfile;
    QVERIFY2(archive.readEntry(QStringLiteral("(listfile)"), &listfile, &error), qPrintable(error));
    const QString collectionEntry = QStringLiteral("Base.SC2Data\\GameData\\DataCollectionData.xml");
    if (!listfile.endsWith('\n')) listfile.append("\r\n");
    listfile.append(collectionEntry.toUtf8() + QByteArrayLiteral("\r\n"));
    const QByteArray collectionXml = QByteArrayLiteral(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
        "<Catalog><CDataCollectionUnit id=\"SC2DH\"><EditorCategories value=\"\"/>"
        "<DataRecord Entry=\"Unit,SC2DH@Unit\"/></CDataCollectionUnit></Catalog>\r\n");
    const QHash<QString, QByteArray> replacements{{collectionEntry, collectionXml},
                                                   {QStringLiteral("(listfile)"), listfile}};
    const QString output = QDir(directory.path()).absoluteFilePath(QStringLiteral("collection.SC2Map"));
    QVERIFY2(archive.saveCopy(output, replacements, {}, &error), qPrintable(error));
    Sc2Archive verified;
    QVERIFY2(verified.load(output, &error), qPrintable(error));
    QByteArray verifiedCollection;
    QVERIFY2(verified.readEntry(collectionEntry, &verifiedCollection, &error), qPrintable(error));
    QCOMPARE(verifiedCollection, collectionXml);
    QByteArray verifiedListfile;
    QVERIFY2(verified.readEntry(QStringLiteral("(listfile)"), &verifiedListfile, &error), qPrintable(error));
    QVERIFY(QString::fromUtf8(verifiedListfile).contains(QStringLiteral("DataCollectionData.xml")));
}

void CoreTests::archiveSaveCopyRemovesEntriesAndUpdatesListfile()
{
#ifndef SC2DH_USE_STORMLIB
    QSKIP("StormLib archive writer is unavailable.");
#else
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString source = QDir(directory.path()).absoluteFilePath(QStringLiteral("cleanup_source.SC2Map"));
    const QString output = QDir(directory.path()).absoluteFilePath(QStringLiteral("cleanup_output.SC2Map"));
    const QString unitEntry = QStringLiteral("Base.SC2Data/GameData/UnitData.xml");
    const QString addedEntry = QStringLiteral("scripts/generated_cleanup.galaxy");
    const QString removedAsset = QStringLiteral("Assets/UnusedTexture.dds");
    const QString removedTrash = QStringLiteral("debug/temp_build.log");
    const QByteArray originalXml = QByteArrayLiteral("<Catalog><CUnit id=\"Before\"/></Catalog>");
    const QByteArray rewrittenXml = QByteArrayLiteral("<Catalog><CUnit id=\"After\"/></Catalog>");
    QString error;

    QVERIFY2(createTestMpqArchive(source,
                                  {
                                      {QStringLiteral("Objects"), QByteArrayLiteral("ObjectUnit { Id = 1 }\n")},
                                      {unitEntry, originalXml},
                                      {removedAsset, QByteArrayLiteral("unused texture payload")},
                                      {removedTrash, QByteArrayLiteral("temporary debug payload")}
                                  },
                                  &error),
             qPrintable(error));

    Sc2Archive archive;
    QVERIFY2(archive.load(source, &error), qPrintable(error));
    QVERIFY2(archive.saveCopy(output,
                              {
                                  {unitEntry, rewrittenXml},
                                  {addedEntry, QByteArrayLiteral("void SC2DH_CleanupGenerated() {}\n")}
                              },
                              {removedAsset, removedTrash},
                              &error),
             qPrintable(error));

    Sc2Archive original;
    QVERIFY2(original.load(source, &error), qPrintable(error));
    QByteArray originalRoundTrip;
    QVERIFY2(original.readEntry(unitEntry, &originalRoundTrip, &error), qPrintable(error));
    QCOMPARE(originalRoundTrip, originalXml);
    QByteArray originalRemoved;
    QVERIFY2(original.readEntry(removedAsset, &originalRemoved, &error), qPrintable(error));

    Sc2Archive verified;
    QVERIFY2(verified.load(output, &error), qPrintable(error));
    QByteArray actualXml;
    QVERIFY2(verified.readEntry(unitEntry, &actualXml, &error), qPrintable(error));
    QCOMPARE(actualXml, rewrittenXml);
    QByteArray added;
    QVERIFY2(verified.readEntry(addedEntry, &added, &error), qPrintable(error));
    QVERIFY(QString::fromUtf8(added).contains(QStringLiteral("SC2DH_CleanupGenerated")));

    QByteArray removedBytes;
    QString removeReadError;
    QVERIFY(!verified.readEntry(removedAsset, &removedBytes, &removeReadError));
    QVERIFY(!verified.readEntry(removedTrash, &removedBytes, &removeReadError));

    QByteArray listfile;
    QVERIFY2(verified.readEntry(QStringLiteral("(listfile)"), &listfile, &error), qPrintable(error));
    const QString listfileText = QString::fromUtf8(listfile).replace(QLatin1Char('\\'), QLatin1Char('/'));
    QVERIFY(listfileText.contains(unitEntry));
    QVERIFY(listfileText.contains(addedEntry));
    QVERIFY(!listfileText.contains(removedAsset));
    QVERIFY(!listfileText.contains(removedTrash));
#endif
}

QTEST_MAIN(CoreTests)
#include "test_core.moc"
