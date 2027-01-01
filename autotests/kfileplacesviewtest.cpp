/*
    This file is part of the KDE project
    SPDX-FileCopyrightText: 2017 Renato Araujo Oliveira Filho <renato.araujo@kdab.com>

    SPDX-License-Identifier: GPL-2.0-only
*/

#include <QFile>
#include <QObject>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <KConfig>
#include <KConfigGroup>
#include <KProtocolInfo>
#include <kfileplacesmodel.h>
#include <kfileplacesview.h>

#include <QApplication>
#include <QHelpEvent>
#include <QIconEngine>
#include <QPaintDevice>
#include <QPaintEngine>
#include <QPainter>
#include <QPixmap>
#include <QSignalSpy>
#include <QStyleOptionViewItem>
#include <QTest>
#include <QToolTip>

static QString bookmarksFile()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/user-places.xbel";
}

class KFilePlacesViewTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    void testUrlChanged_data();
    void testUrlChanged();
    void testSetUrl_data();
    void testSetUrl();
    void testElidedNameGetsATooltip();
    void testSelectionTextColor_data();
    void testSelectionTextColor();
    void testSelectionIconMode_data();
    void testSelectionIconMode();

private:
    QTemporaryDir m_tmpHome;
};

void KFilePlacesViewTest::initTestCase()
{
    QVERIFY(m_tmpHome.isValid());
    qputenv("HOME", m_tmpHome.path().toUtf8());
    qputenv("KDE_FULL_SESSION", "1"); // attempt to enable recentlyused:/ if present, so we only need to test for isKnownProtocol below
    QStandardPaths::setTestModeEnabled(true);

    cleanupTestCase();

    KConfig config(QStringLiteral("baloofilerc"));
    KConfigGroup basicSettings = config.group(QStringLiteral("Basic Settings"));
    basicSettings.writeEntry("Indexing-Enabled", true);
    config.sync();

    qRegisterMetaType<QModelIndex>();

    // Debug code, to help understanding the actual test
    KFilePlacesModel model;
    for (int row = 0; row < model.rowCount(); ++row) {
        const QModelIndex index = model.index(row, 0);
        qDebug() << model.url(index);
    }
}

void KFilePlacesViewTest::cleanupTestCase()
{
    QFile::remove(bookmarksFile());
}

void KFilePlacesViewTest::testUrlChanged_data()
{
    QTest::addColumn<int>("row");
    QTest::addColumn<QString>("expectedUrl");

    int idx = 3; // skip home, trash, remote
    if (KProtocolInfo::isKnownProtocol(QStringLiteral("recentlyused"))) {
        QTest::newRow("Recent Files") << idx++ << QStringLiteral("recentlyused:/files");
        QTest::newRow("Recent Locations") << idx++ << QStringLiteral("recentlyused:/locations");
    } else {
        QTest::newRow("Modified Today") << idx++ << QStringLiteral("timeline:/today");
        ++idx; // Modified Yesterday gets turned into "timeline:/2020-06/2020-06-05"
    }
}

void KFilePlacesViewTest::testUrlChanged()
{
    QFETCH(int, row);
    QFETCH(QString, expectedUrl);

    KFilePlacesModel pm;
    KFilePlacesView pv;
    pv.setModel(&pm);

    QSignalSpy urlChangedSpy(&pv, &KFilePlacesView::urlChanged);
    const QModelIndex targetIndex = pv.model()->index(row, 0);
    pv.scrollTo(targetIndex);
    Q_EMIT pv.clicked(targetIndex);
    QTRY_COMPARE(urlChangedSpy.count(), 1);
    const QList<QVariant> args = urlChangedSpy.takeFirst();
    QCOMPARE(args.at(0).toUrl().toString(), expectedUrl);
}

void KFilePlacesViewTest::testSetUrl_data()
{
    QTest::addColumn<QUrl>("place");
    QTest::addColumn<QUrl>("url");

    QString testPath = QString("file://%1/testSetUrl").arg(m_tmpHome.path());
    QUrl bareUrl = QUrl(testPath);
    QUrl trailingUrl = QUrl(testPath.append("/"));

    QTest::newRow("place-bare-url-bare") << bareUrl << bareUrl;
    QTest::newRow("place-bare-url-trailing") << bareUrl << trailingUrl;
    QTest::newRow("place-trailing-url-bare") << trailingUrl << bareUrl;
    QTest::newRow("place-trailing-url-trailing") << trailingUrl << trailingUrl;
}

void KFilePlacesViewTest::testSetUrl()
{
    QFETCH(QUrl, place);
    QFETCH(QUrl, url);

    KFilePlacesView pv;
    KFilePlacesModel pm;
    pv.setModel(&pm);

    pm.addPlace("testSetUrl", place);
    QModelIndex added = pm.closestItem(place);

    QSignalSpy selectionChangedSpy(pv.selectionModel(), &QItemSelectionModel::selectionChanged);
    pv.setUrl(url);

    QVERIFY(!selectionChangedSpy.isEmpty());
    const QList<QVariant> args = selectionChangedSpy.takeFirst();
    QVERIFY(args.at(0).value<QItemSelection>().indexes().contains(added));
}

void KFilePlacesViewTest::testElidedNameGetsATooltip()
{
    KFilePlacesModel model;
    KFilePlacesView view;
    view.setModel(&model);
    // Narrow enough that no name of a place fits.
    view.resize(60, 400);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));

    // Not the first row of a section: the top of that one is the header area, which has a
    // tooltip rule of its own.
    const QModelIndex index = model.index(1, 0);
    QVERIFY(index.isValid());
    const QString name = index.data(Qt::DisplayRole).toString();

    // The tooltip says what the row holds, which the delegate knows from having drawn it.
    QPixmap target(view.viewport()->size());
    view.viewport()->render(&target);

    const QPoint pos = view.visualRect(index).center();
    QHelpEvent event(QEvent::ToolTip, pos, view.viewport()->mapToGlobal(pos));
    QApplication::sendEvent(view.viewport(), &event);

    QTRY_VERIFY(QToolTip::text().contains(name));
}

namespace
{
class RecordingPaintEngine : public QPaintEngine
{
public:
    bool begin(QPaintDevice *) override
    {
        return true;
    }

    bool end() override
    {
        return true;
    }

    void updateState(const QPaintEngineState &) override
    {
    }

    void drawPolygon(const QPointF *, int, PolygonDrawMode) override
    {
    }

    void drawPixmap(const QRectF &, const QPixmap &, const QRectF &) override
    {
    }

    void drawTextItem(const QPointF &, const QTextItem &) override
    {
        textColors.append(painter()->pen().color());
    }

    Type type() const override
    {
        return QPaintEngine::User;
    }

    QList<QColor> textColors;
};

class RecordingPaintDevice : public QPaintDevice
{
public:
    QPaintEngine *paintEngine() const override
    {
        return &m_engine;
    }

    const QList<QColor> &textColors() const
    {
        return m_engine.textColors;
    }

protected:
    int metric(PaintDeviceMetric m) const override
    {
        switch (m) {
        case PdmWidth:
            return 200;
        case PdmHeight:
            return 32;
        case PdmDpiX:
        case PdmDpiY:
            return 96;
        case PdmDevicePixelRatio:
            return 1;
        case PdmDevicePixelRatioScaled:
            return int(devicePixelRatioFScale());
        default:
            return 0;
        }
    }

private:
    mutable RecordingPaintEngine m_engine;
};

class RecordingIconEngine : public QIconEngine
{
public:
    explicit RecordingIconEngine(QList<QIcon::Mode> *modes)
        : m_modes(modes)
    {
    }

    QPixmap pixmap(const QSize &size, QIcon::Mode mode, QIcon::State) override
    {
        m_modes->append(mode);
        return QPixmap(size);
    }

    void paint(QPainter *, const QRect &, QIcon::Mode, QIcon::State) override
    {
    }

    QIconEngine *clone() const override
    {
        return new RecordingIconEngine(m_modes);
    }

private:
    QList<QIcon::Mode> *m_modes;
};

class CustomIconPlacesModel : public KFilePlacesModel
{
public:
    explicit CustomIconPlacesModel(const QIcon &icon, QObject *parent = nullptr)
        : KFilePlacesModel(parent)
        , m_icon(icon)
    {
    }

    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override
    {
        if (role == Qt::DecorationRole) {
            return m_icon;
        }
        return KFilePlacesModel::data(index, role);
    }

private:
    QIcon m_icon;
};

QStyleOptionViewItem makeItemOption(const KFilePlacesView &view, const QPalette &palette, QStyle::State state)
{
    QStyleOptionViewItem opt;
    opt.rect = QRect(0, 0, 200, 32);
    opt.font = view.font();
    opt.fontMetrics = QFontMetrics(opt.font);
    opt.palette = palette;
    opt.state = state;
    opt.widget = &view;
    return opt;
}
}

void KFilePlacesViewTest::testSelectionTextColor_data()
{
    QTest::addColumn<int>("state");
    QTest::addColumn<QColor>("expectedTextColor");

    QTest::newRow("active-selected") << int(QStyle::State_Enabled | QStyle::State_Selected | QStyle::State_Active) << QColor(0, 255, 0);
    QTest::newRow("inactive-selected") << int(QStyle::State_Enabled | QStyle::State_Selected) << QColor(0, 0, 255);
    QTest::newRow("active-unselected") << int(QStyle::State_Enabled | QStyle::State_Active) << QColor(255, 0, 0);
    QTest::newRow("inactive-unselected") << int(QStyle::State_Enabled) << QColor(128, 0, 0);
    QTest::newRow("disabled-selected") << int(QStyle::State_Selected) << QColor(0, 255, 255);
    QTest::newRow("disabled-unselected") << int(QStyle::State_None) << QColor(64, 0, 0);
}

void KFilePlacesViewTest::testSelectionTextColor()
{
    QFETCH(int, state);
    QFETCH(QColor, expectedTextColor);

    KFilePlacesModel model;
    KFilePlacesView view;
    view.setModel(&model);

    // Row 1 has no section header above it.
    const QModelIndex index = model.index(1, 0);
    QVERIFY(index.isValid());

    QPalette palette;
    palette.setColor(QPalette::Active, QPalette::Text, QColor(255, 0, 0));
    palette.setColor(QPalette::Inactive, QPalette::Text, QColor(128, 0, 0));
    palette.setColor(QPalette::Disabled, QPalette::Text, QColor(64, 0, 0));
    palette.setColor(QPalette::Active, QPalette::HighlightedText, QColor(0, 255, 0));
    palette.setColor(QPalette::Inactive, QPalette::HighlightedText, QColor(0, 0, 255));
    palette.setColor(QPalette::Disabled, QPalette::HighlightedText, QColor(0, 255, 255));

    const QStyleOptionViewItem opt = makeItemOption(view, palette, QStyle::State(state));

    RecordingPaintDevice device;
    {
        QPainter painter(&device);
        view.itemDelegate()->paint(&painter, opt, index);
    }

    QVERIFY(!device.textColors().isEmpty());
    for (const QColor &color : device.textColors()) {
        QCOMPARE(color, expectedTextColor);
    }
}

void KFilePlacesViewTest::testSelectionIconMode_data()
{
    QTest::addColumn<int>("state");
    QTest::addColumn<QColor>("inactiveHighlightedText");
    QTest::addColumn<QIcon::Mode>("expectedMode");

    const QColor normalText(32, 32, 32);
    const QColor activeHighlightText(255, 255, 255);

    QTest::newRow("active-selected") << int(QStyle::State_Enabled | QStyle::State_Selected | QStyle::State_Active) << activeHighlightText << QIcon::Selected;
    QTest::newRow("inactive-selected-same-as-active") << int(QStyle::State_Enabled | QStyle::State_Selected) << activeHighlightText << QIcon::Selected;
    QTest::newRow("inactive-selected-matches-normal-text") << int(QStyle::State_Enabled | QStyle::State_Selected) << normalText << QIcon::Normal;
    QTest::newRow("inactive-unselected") << int(QStyle::State_Enabled) << activeHighlightText << QIcon::Normal;
    QTest::newRow("disabled-selected") << int(QStyle::State_Selected) << activeHighlightText << QIcon::Disabled;
}

void KFilePlacesViewTest::testSelectionIconMode()
{
    QFETCH(int, state);
    QFETCH(QColor, inactiveHighlightedText);
    QFETCH(QIcon::Mode, expectedMode);

    QList<QIcon::Mode> recordedModes;
    QIcon icon(new RecordingIconEngine(&recordedModes));

    CustomIconPlacesModel model(icon);
    KFilePlacesView view;
    view.setModel(&model);

    const QModelIndex index = model.index(1, 0);
    QVERIFY(index.isValid());

    QPalette palette;
    palette.setColor(QPalette::Inactive, QPalette::Text, QColor(32, 32, 32));
    palette.setColor(QPalette::Active, QPalette::HighlightedText, QColor(255, 255, 255));
    palette.setColor(QPalette::Inactive, QPalette::HighlightedText, inactiveHighlightedText);

    const QStyleOptionViewItem opt = makeItemOption(view, palette, QStyle::State(state));

    RecordingPaintDevice device;
    {
        QPainter painter(&device);
        view.itemDelegate()->paint(&painter, opt, index);
    }

    QCOMPARE(recordedModes, QList<QIcon::Mode>{expectedMode});
}

QTEST_MAIN(KFilePlacesViewTest)

#include "kfileplacesviewtest.moc"
