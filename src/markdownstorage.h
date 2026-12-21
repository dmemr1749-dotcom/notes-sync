#ifndef MARKDOWNSTORAGE_H
#define MARKDOWNSTORAGE_H

#include "nodedata.h"
#include <QFileSystemWatcher>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QtSql/QSqlDatabase>

class MarkdownStorage : public QObject
{
    Q_OBJECT
public:
    explicit MarkdownStorage(QObject *parent = nullptr);

    void attachDatabase(const QSqlDatabase &db);
    bool setRootFolder(const QString &folderPath, bool resetIndex);
    void disable();

    bool isEnabled() const;
    bool isSyncing() const;
    QString rootFolder() const;

    bool syncFromDisk();
    void flushPendingWrites();

    void onNodeAdded(int nodeId, const NodeData &node);
    void onNoteContentUpdated(const NodeData &node);
    void onNodeRenamed(int nodeId, const QString &newName);
    void onNodeMoved(int nodeId, int targetFolderId);
    void onNoteRemovedPermanently(int nodeId);
    void onFolderDeleted(int folderId);

signals:
    void externalChangesSynced();

private slots:
    void onWatcherChanged(const QString &path);
    void onWatchDebounceTimeout();
    void onWriteDebounceTimeout();

private:
    void ensureMappingTable();
    void resetIndexTables();
    void rebuildWatcher();
    void writeNoteToDisk(const NodeData &node);

    QString getMappedRelPath(int nodeId) const;
    int getNodeIdForRelPath(const QString &relPath) const;
    qint64 getLastSyncedMtime(int nodeId) const;
    void upsertMapping(int nodeId, const QString &relPath, qint64 mtimeMs);
    void removeMapping(int nodeId);
    void updateMappingPrefix(const QString &oldPrefix, const QString &newPrefix);

    QString getFolderRelPath(int folderId) const;
    QString toAbsolutePath(const QString &relPath) const;
    QString makeUniqueRelPath(const QString &parentRelPath, const QString &baseName, const QString &extension,
                              const QString &excludeRelPath = QString()) const;

    int insertFolderIntoDb(const QString &title, int parentId, qint64 mtimeMs);
    int insertNoteIntoDb(const QString &title, const QString &content, int parentId, qint64 mtimeMs);
    void updateNoteInDb(int nodeId, const QString &title, const QString &content, qint64 mtimeMs);
    void deleteNodeFromDb(int nodeId);
    QString getNoteContentFromDb(int nodeId) const;
    int getNodeParentIdFromDb(int nodeId) const;
    NodeData::Type getNodeTypeFromDb(int nodeId) const;
    QString getNodeAbsolutePathFromDb(int nodeId) const;
    int allocateNextNodeId();
    int nextRelativePosition(int parentId, NodeData::Type nodeType);

    static QString sanitizeName(const QString &rawName, const QString &fallback);
    static QString extractTitleFromContent(const QString &content, const QString &fallbackTitle);
    static bool isHiddenOrTempName(const QString &name);

    QSqlDatabase m_db;
    QString m_rootDir;
    QFileSystemWatcher *m_watcher;
    QTimer *m_watchDebounceTimer;
    QTimer *m_writeDebounceTimer;
    QHash<int, NodeData> m_pendingWrites;
    QHash<int, QString> m_lastWrittenContent;
    bool m_isSyncing;
    bool m_isInternalWrite;
};

#endif // MARKDOWNSTORAGE_H
