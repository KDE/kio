/*
    This file is part of the KDE project
    SPDX-FileCopyrightText: 1998-2009 David Faure <faure@kde.org>

    SPDX-License-Identifier: LGPL-2.0-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
*/

#ifndef KFILEITEMACTIONS_P_H
#define KFILEITEMACTIONS_P_H

#include "config-kiowidgets.h"
#include "kabstractfileitemactionplugin.h"
#include <KConfig>
#include <KDesktopFileAction>
#include <KService>
#include <kfileitem.h>
#include <kfileitemlistproperties.h>

#include <QActionGroup>
#include <QObject>
#include <QPointer>

class KFileItemActions;

typedef QList<KDesktopFileAction> ServiceList;

class KFileItemActionsPrivate : public QObject
{
    Q_OBJECT
    friend class KFileItemActions;

public:
    explicit KFileItemActionsPrivate(KFileItemActions *qq);
    ~KFileItemActionsPrivate() override;

    int insertServicesSubmenus(const QMap<QString, ServiceList> &list, QMenu *menu);
    int insertServices(const ServiceList &list, QMenu *menu);

    // For "open with"
    KService::List associatedApplications();
    QAction *createAppAction(const KService::Ptr &service, bool singleOffer);

    struct ServiceRank {
        int score;
        KService::Ptr service;
    };

    // Inline function for sorting lists of ServiceRank
    static bool lessRank(const ServiceRank &id1, const ServiceRank &id2)
    {
        return id1.score < id2.score;
    }

    QStringList listMimeTypes(const KFileItemList &items);
    QStringList listPreferredServiceIds(const QStringList &mimeTypeList, const QStringList &excludedDesktopEntryNames);

    struct ServiceActionInfo {
        int userItemCount = 0;
        QMenu *menu = nullptr;
    };
    void addServiceActionsTo(QMenu *mainMenuHolder, QMenu *actionsMenuHolder, const QList<QAction *> &additionalActions, const QStringList &excludeList);
    void addPluginActionsTo(QMenu *mainMenuHolder, QMenu *actionsMenuHolder, const QStringList &excludeList);
    void insertOpenWithActionsTo(QAction *before, QMenu *topMenu, const QStringList &excludedDesktopEntryNames);
    static KService::List associatedApplications(const QStringList &mimeTypeList, const QStringList &excludedDesktopEntryNames);

    /**
     * The MIME types of the current items, in the order they first appear.
     *
     * Worked out on first use: KFileItem::mimetype() determines the type, which for
     * a large selection is slow, and the result is only needed once a menu is built.
     */
    const QStringList &mimeTypeList();

    QStringList serviceMenuFilePaths();

public Q_SLOTS:
    void slotRunPreferredApplications();

private:
    void openWithByMime(const KFileItemList &fileItems);

    // Utility function which returns true if the service menu should be displayed
    bool shouldDisplayServiceMenu(const KConfigGroup &cfg, const QString &protocol) const;
    // Utility functions which returns true if the types for the service are set and the exclude types are not contained
    bool checkTypesMatch(const KConfigGroup &cfg) const;
    // Creates a QAction service from KDesktopFileAction connected to the internal executor slot
    QAction *createActionForService(const KDesktopFileAction &serviceAction, const QString &objectName);

private Q_SLOTS:
    // For servicemenus
    void slotExecuteService(QAction *act);
    // For "open with" applications
    void slotRunApplication(QAction *act);
    void slotOpenWithDialog();

public:
    KFileItemActions *const q;
    KFileItemListProperties m_props;
    QStringList m_mimeTypeList;
    bool m_mimeTypeListKnown = false;
    KFileItemList m_fileOpenList;
    QActionGroup m_executeServiceActionGroup;
    QActionGroup m_runApplicationActionGroup;
    QWidget *m_parentWidget;
    // QPointer, not a raw pointer: unlike m_parentWidget (meant to be a long-lived main
    // window), this is commonly a transient object (e.g. Plasma's desktop containment
    // passes its popup QMenu), and KFileItemActions itself is reused across calls, so
    // relying on every caller to clear/refresh this before it could dangle isn't safe.
    QPointer<QObject> m_parentObject;
    QUrl m_currentWorkingDirectory;
    QMenu *m_mainMenu = nullptr;
    KConfig m_config;
    QHash<QString, KAbstractFileItemActionPlugin *> m_loadedPlugins;
    // Actions created by createServiceMenuActions()
    QList<QAction *> m_serviceMenuShortcutActions;
};

Q_DECLARE_METATYPE(KService::Ptr)
Q_DECLARE_METATYPE(KServiceAction)

#endif /* KFILEITEMACTIONS_P_H */
