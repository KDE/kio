/*
    SPDX-FileCopyrightText: 2025 Akseli Lahtinen <akselmo@akselmo.dev>

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

#include "kfileitemselectionemblem.h"
#include "kfileitemdelegate.h"

#include <QAbstractItemDelegate>
#include <QApplication>
#include <QPoint>

KFileItemSelectionEmblem::KFileItemSelectionEmblem(QAbstractItemView *itemView, QModelIndex index, KDirOperator *dirOperator)
{
    m_itemView = itemView;
    m_index = index;
    m_fileItemDelegate = fileItemDelegate();
    m_dirOperator = dirOperator;
    m_fileItem = m_fileItemDelegate->fileItem(m_index);
}

KFileItemSelectionEmblem::~KFileItemSelectionEmblem()
{
}

bool KFileItemSelectionEmblem::isEmblemEnabled()
{
    if (qApp->style()->styleHint(QStyle::SH_ItemView_ActivateItemOnSingleClick)) {
        if (m_dirOperator->dirOnlyMode()) {
            return true;
        } else if ((m_itemView->selectionMode() == QAbstractItemView::ExtendedSelection)) {
            if (m_fileItem.isDir()) {
                return m_dirOperator->isSelected(m_fileItem);
            }
            return true;
        }
    }
    return false;
}

KFileItemDelegate *KFileItemSelectionEmblem::fileItemDelegate()
{
    auto itemDelegate = m_itemView->itemDelegateForIndex(m_index);
    if (itemDelegate) {
        return qobject_cast<KFileItemDelegate *>(itemDelegate);
    }
    return nullptr;
}

void KFileItemSelectionEmblem::updateSelectionEmblemRectForIndex(const int iconSize)
{
    if (m_fileItemDelegate) {
        if (isEmblemEnabled()) {
            m_fileItemDelegate->setSelectionEmblemRect(m_itemView->visualRect(m_index), iconSize);
        } else {
            m_fileItemDelegate->setSelectionEmblemRect(QRect(), 0);
        }
    }
}

bool KFileItemSelectionEmblem::handleMousePressEvent(const QPoint mousePos)
{
    if (isEmblemEnabled() && m_fileItemDelegate && m_fileItemDelegate->selectionEmblemRect().contains(mousePos)) {
        // In SingleSelection mode we just want to toggle one item at a time, not multiple
        const auto toggleMode =
            m_itemView->selectionMode() == QAbstractItemView::SingleSelection ? QItemSelectionModel::ToggleCurrent : QItemSelectionModel::Toggle;
        QItemSelectionModel *selectionModel = m_itemView->selectionModel();
        selectionModel->select(m_index, toggleMode | QItemSelectionModel::Rows);

        // Make the toggled item the current item, so it becomes the anchor for Shift+click
        if (m_index.isValid()) {
            // The view only moves the anchor when the current item changes
            if (selectionModel->currentIndex() == m_index) {
                selectionModel->setCurrentIndex(QModelIndex(), QItemSelectionModel::NoUpdate);
            }
            // Don't scroll the item away from under the mouse
            const bool autoScroll = m_itemView->hasAutoScroll();
            m_itemView->setAutoScroll(false);
            selectionModel->setCurrentIndex(m_index, QItemSelectionModel::NoUpdate);
            m_itemView->setAutoScroll(autoScroll);
        }
        return true;
    }
    return false;
}
