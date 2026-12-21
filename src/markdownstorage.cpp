#include "markdownstorage.h"
#include "nodepath.h"
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QPair>
#include <QRegularExpression>
#include <utility>
#include <QSaveFile>
#include <QSqlError>
#include <QSqlQuery>

namespace {
constexpr int WATCH_DEBOUNCE_MS = 600;
constexpr int WRITE_DEBOUNCE_MS = 450;
constexpr int MAX_FILENAME_LENGTH = 100;
constexpr int MAX_TITLE_LENGTH = 80;
} // namespace

MarkdownStorage::MarkdownStorage(QObject *parent)
    : QObject(parent),
      m_watcher(new QFileSystemWatcher(this)),
      m_watchDebounceTimer(new QTimer(this)),
      m_writeDebounceTimer(new QTimer(this)),
      m_isSyncing(false),
      m_isInternalWrite(false)
{
    m_watchDebounceTimer->setSingleShot(true);
    m_watchDebounceTimer->setInterval(WATCH_DEBOUNCE_MS);
    connect(m_watchDebounceTimer, &QTimer::timeout, this, &MarkdownStorage::onWatchDebounceTimeout);

    m_writeDebounceTimer->setSingleShot(true);
    m_writeDebounceTimer->setInterval(WRITE_DEBOUNCE_MS);
    connect(m_writeDebounceTimer, &QTimer::timeout, this, &MarkdownStorage::onWriteDebounceTimeout);

    connect(m_watcher, &QFileSystemWatcher::directoryChanged, this, &MarkdownStorage::onWatcherChanged);
    connect(m_watcher, &QFileSystemWatcher::fileChanged, this, &MarkdownStorage::onWatcherChanged);
}

void MarkdownStorage::attachDatabase(const QSqlDatabase &db)
{
    m_db = db;
    if (m_db.isOpen()) {
        ensureMappingTable();
    }
}

bool MarkdownStorage::setRootFolder(const QString &folderPath, bool resetIndex)
{
    flushPendingWrites();
    m_watchDebounceTimer->stop();
    m_lastWrittenContent.clear();

    QString cleaned = QDir::cleanPath(folderPath.trimmed());
    if (cleaned.isEmpty()) {
        disable();
        return false;
    }

    QDir dir(cleaned);
    if (!dir.exists()) {
        if (!dir.mkpath(QStringLiteral("."))) {
            qWarning() << "MarkdownStorage: failed to create root folder:" << cleaned;
            return false;
        }
    }

    m_rootDir = dir.absolutePath();
    ensureMappingTable();

    if (resetIndex) {
        resetIndexTables();
    }

    const bool changed = syncFromDisk();
    rebuildWatcher();
    return resetIndex || changed;
}

void MarkdownStorage::disable()
{
    flushPendingWrites();
    m_watchDebounceTimer->stop();
    const QStringList watchedDirs = m_watcher->directories();
    if (!watchedDirs.isEmpty()) {
        m_watcher->removePaths(watchedDirs);
    }
    const QStringList watchedFiles = m_watcher->files();
    if (!watchedFiles.isEmpty()) {
        m_watcher->removePaths(watchedFiles);
    }
    m_rootDir.clear();
    m_lastWrittenContent.clear();
}

bool MarkdownStorage::isEnabled() const
{
    return !m_rootDir.isEmpty() && m_db.isOpen();
}

bool MarkdownStorage::isSyncing() const
{
    return m_isSyncing;
}

QString MarkdownStorage::rootFolder() const
{
    return m_rootDir;
}

void MarkdownStorage::ensureMappingTable()
{
    if (!m_db.isOpen()) {
        return;
    }
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral(
                "CREATE TABLE IF NOT EXISTS md_file_map ("
                "    node_id INTEGER PRIMARY KEY,"
                "    rel_path TEXT NOT NULL UNIQUE,"
                "    last_synced_mtime INTEGER NOT NULL DEFAULT 0"
                ");"))) {
        qWarning() << "MarkdownStorage: failed to create md_file_map:" << query.lastError();
    }
}

void MarkdownStorage::resetIndexTables()
{
    if (!m_db.isOpen()) {
        return;
    }
    QSqlQuery query(m_db);
    m_db.transaction();
    query.exec(QStringLiteral("DELETE FROM node_table WHERE id > 2;"));
    query.exec(QStringLiteral("DELETE FROM tag_relationship;"));
    query.exec(QStringLiteral("DELETE FROM md_file_map;"));
    query.exec(QStringLiteral("UPDATE metadata SET value = 3 WHERE key = 'next_node_id';"));
    m_db.commit();
}

void MarkdownStorage::rebuildWatcher()
{
    const QStringList oldDirs = m_watcher->directories();
    if (!oldDirs.isEmpty()) {
        m_watcher->removePaths(oldDirs);
    }
    const QStringList oldFiles = m_watcher->files();
    if (!oldFiles.isEmpty()) {
        m_watcher->removePaths(oldFiles);
    }

    if (m_rootDir.isEmpty() || !QDir(m_rootDir).exists()) {
        return;
    }

    QStringList dirsToWatch;
    dirsToWatch.append(m_rootDir);

    QDirIterator it(m_rootDir, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString subDirPath = it.next();
        const QString relPath = QDir(m_rootDir).relativeFilePath(subDirPath);
        const QStringList parts = relPath.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        bool skip = false;
        for (const QString &part : parts) {
            if (isHiddenOrTempName(part)) {
                skip = true;
                break;
            }
        }
        if (!skip) {
            dirsToWatch.append(subDirPath);
        }
    }

    if (!dirsToWatch.isEmpty()) {
        m_watcher->addPaths(dirsToWatch);
    }
}

void MarkdownStorage::onWatcherChanged(const QString &path)
{
    Q_UNUSED(path);
    if (!isEnabled() || m_isInternalWrite || m_isSyncing) {
        return;
    }
    m_watchDebounceTimer->start();
}

void MarkdownStorage::onWatchDebounceTimeout()
{
    if (!isEnabled() || m_isInternalWrite || m_isSyncing) {
        return;
    }
    if (syncFromDisk()) {
        emit externalChangesSynced();
    }
    rebuildWatcher();
}

void MarkdownStorage::onWriteDebounceTimeout()
{
    flushPendingWrites();
}

void MarkdownStorage::flushPendingWrites()
{
    m_writeDebounceTimer->stop();
    if (!isEnabled() || m_pendingWrites.isEmpty()) {
        m_pendingWrites.clear();
        return;
    }

    const QList<NodeData> notesToWrite = m_pendingWrites.values();
    m_pendingWrites.clear();

    for (const NodeData &note : notesToWrite) {
        writeNoteToDisk(note);
    }
}

bool MarkdownStorage::syncFromDisk()
{
    if (!isEnabled() || m_isSyncing) {
        return false;
    }

    m_isSyncing = true;
    bool changed = false;

    QDir rootDir(m_rootDir);
    if (!rootDir.exists()) {
        m_isSyncing = false;
        return false;
    }

    QSet<QString> seenRelPaths;
    QHash<QString, int> folderRelToId;
    folderRelToId.insert(QString(), DEFAULT_NOTES_FOLDER_ID);

    // 1. Discover all non-hidden directories first (sorted so parents precede children)
    QStringList discoveredDirs;
    QStringList discoveredMdFiles;

    QDirIterator it(m_rootDir, QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString absPath = it.next();
        const QFileInfo fi = it.fileInfo();
        const QString relPath = rootDir.relativeFilePath(absPath);
        const QStringList parts = relPath.split(QLatin1Char('/'), Qt::SkipEmptyParts);

        bool skip = false;
        for (const QString &part : parts) {
            if (isHiddenOrTempName(part)) {
                skip = true;
                break;
            }
        }
        if (skip) {
            continue;
        }

        if (fi.isDir()) {
            discoveredDirs.append(relPath);
        } else if (fi.isFile() && fi.suffix().compare(QStringLiteral("md"), Qt::CaseInsensitive) == 0) {
            discoveredMdFiles.append(relPath);
        }
    }

    discoveredDirs.sort(Qt::CaseInsensitive);
    discoveredMdFiles.sort(Qt::CaseInsensitive);

    m_db.transaction();

    // 2. Sync directories -> Folder nodes
    for (const QString &relDir : std::as_const(discoveredDirs)) {
        seenRelPaths.insert(relDir);

        int existingId = getNodeIdForRelPath(relDir);
        if (existingId != INVALID_NODE_ID) {
            folderRelToId.insert(relDir, existingId);
            continue;
        }

        const int slashIdx = relDir.lastIndexOf(QLatin1Char('/'));
        const QString parentRel = (slashIdx >= 0) ? relDir.left(slashIdx) : QString();
        const QString folderName = (slashIdx >= 0) ? relDir.mid(slashIdx + 1) : relDir;
        const int parentId = parentRel.isEmpty() ? ROOT_FOLDER_ID : folderRelToId.value(parentRel, ROOT_FOLDER_ID);

        const QFileInfo fi(toAbsolutePath(relDir));
        const qint64 mtimeMs = fi.lastModified().toMSecsSinceEpoch();
        const int newId = insertFolderIntoDb(folderName, parentId, mtimeMs);
        if (newId != INVALID_NODE_ID) {
            upsertMapping(newId, relDir, mtimeMs);
            folderRelToId.insert(relDir, newId);
            changed = true;
        }
    }

    // 3. Sync .md files -> Note nodes
    for (const QString &relFile : std::as_const(discoveredMdFiles)) {
        seenRelPaths.insert(relFile);

        const QString absPath = toAbsolutePath(relFile);
        const QFileInfo fi(absPath);
        const qint64 diskMtime = fi.lastModified().toMSecsSinceEpoch();

        const int slashIdx = relFile.lastIndexOf(QLatin1Char('/'));
        const QString parentRel = (slashIdx >= 0) ? relFile.left(slashIdx) : QString();
        const int parentId = parentRel.isEmpty() ? DEFAULT_NOTES_FOLDER_ID : folderRelToId.value(parentRel, DEFAULT_NOTES_FOLDER_ID);

        const int existingId = getNodeIdForRelPath(relFile);
        if (existingId != INVALID_NODE_ID) {
            // Skip notes currently queued for write from the local editor
            if (m_pendingWrites.contains(existingId)) {
                continue;
            }
            const qint64 lastSyncedMtime = getLastSyncedMtime(existingId);
            if (diskMtime == lastSyncedMtime) {
                continue;
            }

            QFile file(absPath);
            if (!file.open(QIODevice::ReadOnly)) {
                continue;
            }
            QString diskContent = QString::fromUtf8(file.readAll());
            file.close();
            diskContent.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));

            const QString dbContent = getNoteContentFromDb(existingId);
            if (diskContent != dbContent) {
                const QString title = extractTitleFromContent(diskContent, fi.completeBaseName());
                updateNoteInDb(existingId, title, diskContent, diskMtime);
                m_lastWrittenContent.insert(existingId, diskContent);
                changed = true;
            }
            upsertMapping(existingId, relFile, diskMtime);
        } else {
            QFile file(absPath);
            if (!file.open(QIODevice::ReadOnly)) {
                continue;
            }
            QString diskContent = QString::fromUtf8(file.readAll());
            file.close();
            diskContent.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));

            const QString title = extractTitleFromContent(diskContent, fi.completeBaseName());
            const int newId = insertNoteIntoDb(title, diskContent, parentId, diskMtime);
            if (newId != INVALID_NODE_ID) {
                upsertMapping(newId, relFile, diskMtime);
                m_lastWrittenContent.insert(newId, diskContent);
                changed = true;
            }
        }
    }

    // 4. Remove nodes that no longer exist on disk (excluding notes in Trash)
    QList<int> staleNodeIds;
    {
        QSqlQuery query(m_db);
        if (query.exec(QStringLiteral("SELECT node_id, rel_path FROM md_file_map;"))) {
            while (query.next()) {
                const int nodeId = query.value(0).toInt();
                const QString relPath = query.value(1).toString();
                if (relPath.startsWith(QStringLiteral(".trash/"))) {
                    continue;
                }
                if (!seenRelPaths.contains(relPath) && !m_pendingWrites.contains(nodeId)) {
                    staleNodeIds.append(nodeId);
                }
            }
        }
    }

    for (int staleId : std::as_const(staleNodeIds)) {
        if (getNodeParentIdFromDb(staleId) == TRASH_FOLDER_ID) {
            continue;
        }
        deleteNodeFromDb(staleId);
        removeMapping(staleId);
        m_lastWrittenContent.remove(staleId);
        changed = true;
    }

    m_db.commit();

    m_isSyncing = false;
    return changed;
}

void MarkdownStorage::onNodeAdded(int nodeId, const NodeData &node)
{
    if (!isEnabled() || m_isSyncing || nodeId <= DEFAULT_NOTES_FOLDER_ID) {
        return;
    }

    m_isInternalWrite = true;

    if (node.nodeType() == NodeData::Type::Folder) {
        const QString parentRel = getFolderRelPath(node.parentId());
        const QString safeName = sanitizeName(node.fullTitle(), QStringLiteral("New Folder"));
        const QString relPath = makeUniqueRelPath(parentRel, safeName, QString());
        const QString absPath = toAbsolutePath(relPath);

        if (QDir().mkpath(absPath)) {
            const qint64 mtimeMs = QFileInfo(absPath).lastModified().toMSecsSinceEpoch();
            upsertMapping(nodeId, relPath, mtimeMs);
            m_watcher->addPath(absPath);
        }
    } else if (node.nodeType() == NodeData::Type::Note) {
        NodeData copy = node;
        copy.setId(nodeId);
        writeNoteToDisk(copy);
    }

    m_isInternalWrite = false;
}

void MarkdownStorage::onNoteContentUpdated(const NodeData &node)
{
    if (!isEnabled() || m_isSyncing || node.id() <= DEFAULT_NOTES_FOLDER_ID) {
        return;
    }
    // Skip disk write if content did not change (e.g. scrollbar-only update)
    auto it = m_lastWrittenContent.constFind(node.id());
    if (it != m_lastWrittenContent.constEnd() && it.value() == node.content() && !getMappedRelPath(node.id()).isEmpty()) {
        return;
    }
    m_pendingWrites.insert(node.id(), node);
    m_writeDebounceTimer->start();
}

void MarkdownStorage::writeNoteToDisk(const NodeData &node)
{
    if (!isEnabled() || node.id() <= DEFAULT_NOTES_FOLDER_ID) {
        return;
    }

    m_isInternalWrite = true;

    const int parentId = (node.parentId() != INVALID_NODE_ID) ? node.parentId() : getNodeParentIdFromDb(node.id());
    const QString parentRel = (parentId == TRASH_FOLDER_ID) ? QStringLiteral(".trash") : getFolderRelPath(parentId);
    const QString oldRelPath = getMappedRelPath(node.id());

    const QString rawTitle = extractTitleFromContent(node.content(), node.fullTitle());
    const QString safeBase = sanitizeName(rawTitle, QStringLiteral("Untitled"));

    QString targetRelPath = oldRelPath;
    const QString desiredPrefix = parentRel.isEmpty() ? QString() : (parentRel + QLatin1Char('/'));
    const QString desiredExact = desiredPrefix + safeBase + QStringLiteral(".md");

    if (oldRelPath.isEmpty()) {
        targetRelPath = makeUniqueRelPath(parentRel, safeBase, QStringLiteral(".md"));
    } else {
        // Check if parent folder or title base changed
        const int oldSlash = oldRelPath.lastIndexOf(QLatin1Char('/'));
        const QString oldParent = (oldSlash >= 0) ? oldRelPath.left(oldSlash) : QString();
        const QString oldFileName = (oldSlash >= 0) ? oldRelPath.mid(oldSlash + 1) : oldRelPath;
        const QString oldBase = oldFileName.endsWith(QStringLiteral(".md"), Qt::CaseInsensitive)
                ? oldFileName.left(oldFileName.size() - 3)
                : oldFileName;

        if (oldParent != parentRel || oldBase != safeBase) {
            targetRelPath = makeUniqueRelPath(parentRel, safeBase, QStringLiteral(".md"), oldRelPath);
            if (targetRelPath != oldRelPath) {
                const QString oldAbs = toAbsolutePath(oldRelPath);
                const QString newAbs = toAbsolutePath(targetRelPath);
                QDir().mkpath(QFileInfo(newAbs).absolutePath());
                if (QFile::exists(oldAbs)) {
                    QFile::rename(oldAbs, newAbs);
                }
            }
        } else if (oldRelPath != desiredExact) {
            targetRelPath = oldRelPath;
        }
    }

    const QString absPath = toAbsolutePath(targetRelPath);
    QDir().mkpath(QFileInfo(absPath).absolutePath());

    QSaveFile saveFile(absPath);
    if (saveFile.open(QIODevice::WriteOnly)) {
        saveFile.write(node.content().toUtf8());
        if (saveFile.commit()) {
            const qint64 newMtime = QFileInfo(absPath).lastModified().toMSecsSinceEpoch();
            upsertMapping(node.id(), targetRelPath, newMtime);
            m_lastWrittenContent.insert(node.id(), node.content());
        } else {
            qWarning() << "MarkdownStorage: failed to commit file:" << absPath << saveFile.errorString();
        }
    } else {
        qWarning() << "MarkdownStorage: failed to open file for writing:" << absPath << saveFile.errorString();
    }

    m_isInternalWrite = false;
}

void MarkdownStorage::onNodeRenamed(int nodeId, const QString &newName)
{
    if (!isEnabled() || m_isSyncing || nodeId <= DEFAULT_NOTES_FOLDER_ID) {
        return;
    }

    flushPendingWrites();

    const QString oldRelPath = getMappedRelPath(nodeId);
    if (oldRelPath.isEmpty()) {
        return;
    }

    m_isInternalWrite = true;

    const NodeData::Type type = getNodeTypeFromDb(nodeId);
    const int slashIdx = oldRelPath.lastIndexOf(QLatin1Char('/'));
    const QString parentRel = (slashIdx >= 0) ? oldRelPath.left(slashIdx) : QString();

    if (type == NodeData::Type::Folder) {
        const QString safeName = sanitizeName(newName, QStringLiteral("Folder"));
        const QString newRelPath = makeUniqueRelPath(parentRel, safeName, QString(), oldRelPath);
        if (newRelPath != oldRelPath) {
            const QString oldAbs = toAbsolutePath(oldRelPath);
            const QString newAbs = toAbsolutePath(newRelPath);
            if (QDir().rename(oldAbs, newAbs)) {
                const qint64 mtimeMs = QFileInfo(newAbs).lastModified().toMSecsSinceEpoch();
                upsertMapping(nodeId, newRelPath, mtimeMs);
                updateMappingPrefix(oldRelPath + QLatin1Char('/'), newRelPath + QLatin1Char('/'));
                rebuildWatcher();
            }
        }
    } else {
        const QString safeName = sanitizeName(newName, QStringLiteral("Untitled"));
        const QString newRelPath = makeUniqueRelPath(parentRel, safeName, QStringLiteral(".md"), oldRelPath);
        if (newRelPath != oldRelPath) {
            const QString oldAbs = toAbsolutePath(oldRelPath);
            const QString newAbs = toAbsolutePath(newRelPath);
            if (QFile::rename(oldAbs, newAbs)) {
                const qint64 mtimeMs = QFileInfo(newAbs).lastModified().toMSecsSinceEpoch();
                upsertMapping(nodeId, newRelPath, mtimeMs);
            }
        }
    }

    m_isInternalWrite = false;
}

void MarkdownStorage::onNodeMoved(int nodeId, int targetFolderId)
{
    if (!isEnabled() || m_isSyncing || nodeId <= DEFAULT_NOTES_FOLDER_ID) {
        return;
    }

    flushPendingWrites();

    const QString oldRelPath = getMappedRelPath(nodeId);
    if (oldRelPath.isEmpty()) {
        return;
    }

    m_isInternalWrite = true;

    const NodeData::Type type = getNodeTypeFromDb(nodeId);
    const QString targetParentRel = (targetFolderId == TRASH_FOLDER_ID) ? QStringLiteral(".trash") : getFolderRelPath(targetFolderId);
    const QFileInfo oldFi(toAbsolutePath(oldRelPath));

    QString newRelPath;
    if (type == NodeData::Type::Folder) {
        newRelPath = makeUniqueRelPath(targetParentRel, oldFi.fileName(), QString(), oldRelPath);
    } else {
        newRelPath = makeUniqueRelPath(targetParentRel, oldFi.completeBaseName(), QStringLiteral(".md"), oldRelPath);
    }

    if (newRelPath != oldRelPath) {
        const QString oldAbs = toAbsolutePath(oldRelPath);
        const QString newAbs = toAbsolutePath(newRelPath);
        QDir().mkpath(QFileInfo(newAbs).absolutePath());

        bool moved = false;
        if (type == NodeData::Type::Folder) {
            moved = QDir().rename(oldAbs, newAbs);
        } else {
            moved = QFile::rename(oldAbs, newAbs);
        }

        if (moved) {
            const qint64 mtimeMs = QFileInfo(newAbs).lastModified().toMSecsSinceEpoch();
            upsertMapping(nodeId, newRelPath, mtimeMs);
            if (type == NodeData::Type::Folder) {
                updateMappingPrefix(oldRelPath + QLatin1Char('/'), newRelPath + QLatin1Char('/'));
                rebuildWatcher();
            }
        }
    }

    m_isInternalWrite = false;
}

void MarkdownStorage::onNoteRemovedPermanently(int nodeId)
{
    m_pendingWrites.remove(nodeId);
    m_lastWrittenContent.remove(nodeId);

    if (!isEnabled() || m_isSyncing) {
        return;
    }

    const QString relPath = getMappedRelPath(nodeId);
    if (relPath.isEmpty()) {
        return;
    }

    m_isInternalWrite = true;
    const QString absPath = toAbsolutePath(relPath);
    if (QFile::exists(absPath)) {
        QFile::remove(absPath);
    }
    removeMapping(nodeId);
    m_isInternalWrite = false;
}

void MarkdownStorage::onFolderDeleted(int folderId)
{
    if (!isEnabled() || m_isSyncing || folderId <= DEFAULT_NOTES_FOLDER_ID) {
        return;
    }

    const QString relPath = getMappedRelPath(folderId);
    if (relPath.isEmpty()) {
        return;
    }

    m_isInternalWrite = true;

    const QString absPath = toAbsolutePath(relPath);
    QDir dir(absPath);
    if (dir.exists()) {
        dir.removeRecursively();
    }

    // Clean up mapping for folder and any leftover subfolder mappings
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("DELETE FROM md_file_map WHERE node_id = :id OR rel_path LIKE :prefix;"));
    query.bindValue(QStringLiteral(":id"), folderId);
    query.bindValue(QStringLiteral(":prefix"), relPath + QStringLiteral("/%"));
    query.exec();

    rebuildWatcher();
    m_isInternalWrite = false;
}

QString MarkdownStorage::getMappedRelPath(int nodeId) const
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT rel_path FROM md_file_map WHERE node_id = :id LIMIT 1;"));
    query.bindValue(QStringLiteral(":id"), nodeId);
    if (query.exec() && query.next()) {
        return query.value(0).toString();
    }
    return QString();
}

int MarkdownStorage::getNodeIdForRelPath(const QString &relPath) const
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT node_id FROM md_file_map WHERE rel_path = :rel_path LIMIT 1;"));
    query.bindValue(QStringLiteral(":rel_path"), relPath);
    if (query.exec() && query.next()) {
        return query.value(0).toInt();
    }
    return INVALID_NODE_ID;
}

qint64 MarkdownStorage::getLastSyncedMtime(int nodeId) const
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT last_synced_mtime FROM md_file_map WHERE node_id = :id LIMIT 1;"));
    query.bindValue(QStringLiteral(":id"), nodeId);
    if (query.exec() && query.next()) {
        return query.value(0).toLongLong();
    }
    return 0;
}

void MarkdownStorage::upsertMapping(int nodeId, const QString &relPath, qint64 mtimeMs)
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
            "INSERT INTO md_file_map (node_id, rel_path, last_synced_mtime) "
            "VALUES (:id, :rel_path, :mtime) "
            "ON CONFLICT(node_id) DO UPDATE SET rel_path = excluded.rel_path, last_synced_mtime = excluded.last_synced_mtime;"));
    query.bindValue(QStringLiteral(":id"), nodeId);
    query.bindValue(QStringLiteral(":rel_path"), relPath);
    query.bindValue(QStringLiteral(":mtime"), mtimeMs);
    if (!query.exec()) {
        qWarning() << "MarkdownStorage::upsertMapping failed:" << query.lastError();
    }
}

void MarkdownStorage::removeMapping(int nodeId)
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("DELETE FROM md_file_map WHERE node_id = :id;"));
    query.bindValue(QStringLiteral(":id"), nodeId);
    query.exec();
}

void MarkdownStorage::updateMappingPrefix(const QString &oldPrefix, const QString &newPrefix)
{
    QSqlQuery selectQuery(m_db);
    selectQuery.prepare(QStringLiteral("SELECT node_id, rel_path FROM md_file_map WHERE rel_path LIKE :prefix;"));
    selectQuery.bindValue(QStringLiteral(":prefix"), oldPrefix + QLatin1Char('%'));
    if (!selectQuery.exec()) {
        return;
    }

    QList<QPair<int, QString>> updates;
    while (selectQuery.next()) {
        const int id = selectQuery.value(0).toInt();
        const QString rel = selectQuery.value(1).toString();
        if (rel.startsWith(oldPrefix)) {
            updates.append({ id, newPrefix + rel.mid(oldPrefix.size()) });
        }
    }

    QSqlQuery updateQuery(m_db);
    updateQuery.prepare(QStringLiteral("UPDATE md_file_map SET rel_path = :rel_path WHERE node_id = :id;"));
    for (const auto &entry : std::as_const(updates)) {
        updateQuery.bindValue(QStringLiteral(":rel_path"), entry.second);
        updateQuery.bindValue(QStringLiteral(":id"), entry.first);
        updateQuery.exec();
    }
}

QString MarkdownStorage::getFolderRelPath(int folderId) const
{
    if (folderId == ROOT_FOLDER_ID || folderId == DEFAULT_NOTES_FOLDER_ID || folderId == INVALID_NODE_ID) {
        return QString();
    }
    if (folderId == TRASH_FOLDER_ID) {
        return QStringLiteral(".trash");
    }
    return getMappedRelPath(folderId);
}

QString MarkdownStorage::toAbsolutePath(const QString &relPath) const
{
    if (relPath.isEmpty()) {
        return m_rootDir;
    }
    return QDir::cleanPath(m_rootDir + QLatin1Char('/') + relPath);
}

QString MarkdownStorage::makeUniqueRelPath(const QString &parentRelPath, const QString &baseName, const QString &extension,
                                           const QString &excludeRelPath) const
{
    const QString prefix = parentRelPath.isEmpty() ? QString() : (parentRelPath + QLatin1Char('/'));
    QString candidate = prefix + baseName + extension;
    int counter = 2;

    while (true) {
        const bool isSelf = (!excludeRelPath.isEmpty() && candidate.compare(excludeRelPath, Qt::CaseInsensitive) == 0);
        if (isSelf) {
            return candidate;
        }
        const QString absCandidate = toAbsolutePath(candidate);
        if (!QFileInfo::exists(absCandidate) && getNodeIdForRelPath(candidate) == INVALID_NODE_ID) {
            return candidate;
        }
        candidate = QStringLiteral("%1%2 (%3)%4").arg(prefix, baseName, QString::number(counter++), extension);
    }
}

int MarkdownStorage::allocateNextNodeId()
{
    QSqlQuery query(m_db);
    int nextId = 3;
    if (query.exec(QStringLiteral("SELECT value FROM metadata WHERE key = 'next_node_id' LIMIT 1;")) && query.next()) {
        nextId = query.value(0).toInt();
    }
    if (nextId < 3) {
        nextId = 3;
    }
    query.clear();
    query.prepare(QStringLiteral("UPDATE metadata SET value = :val WHERE key = 'next_node_id';"));
    query.bindValue(QStringLiteral(":val"), nextId + 1);
    query.exec();
    return nextId;
}

int MarkdownStorage::nextRelativePosition(int parentId, NodeData::Type nodeType)
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT MAX(relative_position) FROM node_table WHERE parent_id = :pid AND node_type = :ntype;"));
    query.bindValue(QStringLiteral(":pid"), parentId);
    query.bindValue(QStringLiteral(":ntype"), static_cast<int>(nodeType));
    if (query.exec() && query.next() && !query.value(0).isNull()) {
        return query.value(0).toInt() + 1;
    }
    return 0;
}

QString MarkdownStorage::getNodeAbsolutePathFromDb(int nodeId) const
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT absolute_path FROM node_table WHERE id = :id LIMIT 1;"));
    query.bindValue(QStringLiteral(":id"), nodeId);
    if (query.exec() && query.next()) {
        return query.value(0).toString();
    }
    return QStringLiteral("/0");
}

int MarkdownStorage::insertFolderIntoDb(const QString &title, int parentId, qint64 mtimeMs)
{
    const int nodeId = allocateNextNodeId();
    const int relPos = nextRelativePosition(parentId, NodeData::Type::Folder);
    const QString absPath = getNodeAbsolutePathFromDb(parentId) + PATH_SEPARATOR + QString::number(nodeId);

    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
            "INSERT INTO node_table "
            "(id, title, creation_date, modification_date, deletion_date, content, node_type, parent_id, "
            "relative_position, scrollbar_position, absolute_path, is_pinned_note, relative_position_an, child_notes_count) "
            "VALUES (:id, :title, :ctime, :mtime, -1, '', :ntype, :pid, :rpos, 0, :apath, 0, 0, 0);"));
    query.bindValue(QStringLiteral(":id"), nodeId);
    query.bindValue(QStringLiteral(":title"), title);
    query.bindValue(QStringLiteral(":ctime"), mtimeMs);
    query.bindValue(QStringLiteral(":mtime"), mtimeMs);
    query.bindValue(QStringLiteral(":ntype"), static_cast<int>(NodeData::Type::Folder));
    query.bindValue(QStringLiteral(":pid"), parentId);
    query.bindValue(QStringLiteral(":rpos"), relPos);
    query.bindValue(QStringLiteral(":apath"), absPath);
    if (!query.exec()) {
        qWarning() << "MarkdownStorage::insertFolderIntoDb failed:" << query.lastError();
        return INVALID_NODE_ID;
    }
    return nodeId;
}

int MarkdownStorage::insertNoteIntoDb(const QString &title, const QString &content, int parentId, qint64 mtimeMs)
{
    const int nodeId = allocateNextNodeId();
    const int relPos = nextRelativePosition(parentId, NodeData::Type::Note);
    const QString absPath = getNodeAbsolutePathFromDb(parentId) + PATH_SEPARATOR + QString::number(nodeId);

    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
            "INSERT INTO node_table "
            "(id, title, creation_date, modification_date, deletion_date, content, node_type, parent_id, "
            "relative_position, scrollbar_position, absolute_path, is_pinned_note, relative_position_an, child_notes_count) "
            "VALUES (:id, :title, :ctime, :mtime, -1, :content, :ntype, :pid, :rpos, 0, :apath, 0, 0, 0);"));
    query.bindValue(QStringLiteral(":id"), nodeId);
    query.bindValue(QStringLiteral(":title"), title);
    query.bindValue(QStringLiteral(":ctime"), mtimeMs);
    query.bindValue(QStringLiteral(":mtime"), mtimeMs);
    query.bindValue(QStringLiteral(":content"), content);
    query.bindValue(QStringLiteral(":ntype"), static_cast<int>(NodeData::Type::Note));
    query.bindValue(QStringLiteral(":pid"), parentId);
    query.bindValue(QStringLiteral(":rpos"), relPos);
    query.bindValue(QStringLiteral(":apath"), absPath);
    if (!query.exec()) {
        qWarning() << "MarkdownStorage::insertNoteIntoDb failed:" << query.lastError();
        return INVALID_NODE_ID;
    }
    return nodeId;
}

void MarkdownStorage::updateNoteInDb(int nodeId, const QString &title, const QString &content, qint64 mtimeMs)
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
            "UPDATE node_table SET title = :title, content = :content, modification_date = :mtime "
            "WHERE id = :id;"));
    query.bindValue(QStringLiteral(":title"), title);
    query.bindValue(QStringLiteral(":content"), content);
    query.bindValue(QStringLiteral(":mtime"), mtimeMs);
    query.bindValue(QStringLiteral(":id"), nodeId);
    query.exec();
}

void MarkdownStorage::deleteNodeFromDb(int nodeId)
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("DELETE FROM node_table WHERE id = :id;"));
    query.bindValue(QStringLiteral(":id"), nodeId);
    query.exec();

    query.clear();
    query.prepare(QStringLiteral("DELETE FROM tag_relationship WHERE node_id = :id;"));
    query.bindValue(QStringLiteral(":id"), nodeId);
    query.exec();
}

QString MarkdownStorage::getNoteContentFromDb(int nodeId) const
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT content FROM node_table WHERE id = :id LIMIT 1;"));
    query.bindValue(QStringLiteral(":id"), nodeId);
    if (query.exec() && query.next()) {
        return query.value(0).toString();
    }
    return QString();
}

int MarkdownStorage::getNodeParentIdFromDb(int nodeId) const
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT parent_id FROM node_table WHERE id = :id LIMIT 1;"));
    query.bindValue(QStringLiteral(":id"), nodeId);
    if (query.exec() && query.next()) {
        return query.value(0).toInt();
    }
    return INVALID_NODE_ID;
}

NodeData::Type MarkdownStorage::getNodeTypeFromDb(int nodeId) const
{
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT node_type FROM node_table WHERE id = :id LIMIT 1;"));
    query.bindValue(QStringLiteral(":id"), nodeId);
    if (query.exec() && query.next()) {
        return static_cast<NodeData::Type>(query.value(0).toInt());
    }
    return NodeData::Type::Note;
}

QString MarkdownStorage::sanitizeName(const QString &rawName, const QString &fallback)
{
    QString name = rawName;
    // Strip leading Markdown heading markers like "# ", "## "
    static const QRegularExpression headingPrefix(QStringLiteral(R"(^\s*#{1,6}\s+)"));
    name.remove(headingPrefix);
    name = name.simplified();

    // Replace Windows/cross-platform invalid filename characters
    static const QRegularExpression invalidChars(QStringLiteral(R"([\/\\:*?"<>|\x00-\x1F])"));
    name.replace(invalidChars, QStringLiteral("_"));

    // Windows forbids trailing dots or spaces
    while (name.endsWith(QLatin1Char('.')) || name.endsWith(QLatin1Char(' '))) {
        name.chop(1);
    }

    if (name.size() > MAX_FILENAME_LENGTH) {
        name = name.left(MAX_FILENAME_LENGTH).trimmed();
    }

    if (name.isEmpty()) {
        name = fallback;
    }

    // Guard Windows reserved device names
    static const QSet<QString> reservedNames = {
        QStringLiteral("CON"),  QStringLiteral("PRN"),  QStringLiteral("AUX"),  QStringLiteral("NUL"),
        QStringLiteral("COM1"), QStringLiteral("COM2"), QStringLiteral("COM3"), QStringLiteral("COM4"),
        QStringLiteral("COM5"), QStringLiteral("COM6"), QStringLiteral("COM7"), QStringLiteral("COM8"),
        QStringLiteral("COM9"), QStringLiteral("LPT1"), QStringLiteral("LPT2"), QStringLiteral("LPT3"),
        QStringLiteral("LPT4"), QStringLiteral("LPT5"), QStringLiteral("LPT6"), QStringLiteral("LPT7"),
        QStringLiteral("LPT8"), QStringLiteral("LPT9"),
    };
    if (reservedNames.contains(name.toUpper())) {
        name.append(QLatin1Char('_'));
    }

    return name;
}

QString MarkdownStorage::extractTitleFromContent(const QString &content, const QString &fallbackTitle)
{
    const QStringList lines = content.split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        const QString trimmed = line.trimmed();
        if (!trimmed.isEmpty()) {
            return trimmed.left(MAX_TITLE_LENGTH);
        }
    }
    return fallbackTitle.isEmpty() ? QStringLiteral("Untitled") : fallbackTitle.left(MAX_TITLE_LENGTH);
}

bool MarkdownStorage::isHiddenOrTempName(const QString &name)
{
    if (name.isEmpty() || name.startsWith(QLatin1Char('.'))) {
        return true;
    }
    // Ignore Syncthing temporary files
    if (name.startsWith(QStringLiteral("~syncthing~")) || name.endsWith(QStringLiteral(".tmp"))) {
        return true;
    }
    return false;
}
