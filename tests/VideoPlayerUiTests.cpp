#include "DatabaseManager.h"
#include "IconFont.h"
#include "IndexSheetGenerator.h"
#include "MainWindow.h"
#include "KoreanWidgetTranslator.h"
#include <QDialogButtonBox>
#include <QMenuBar>
#include "OptionsDialog.h"
#include "ThemeManager.h"

#include <QAction>
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QSlider>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTextEdit>
#include <QtTest>

namespace
{
template<typename T>
T* named(QWidget& window, const QString& name)
{
    for (auto* child : window.findChildren<T*>())
        if (child->accessibleName() == name)
            return child;
    return nullptr;
}

// Optional screenshots for inspecting UI changes in a local build.
void capture(QWidget& widget, const QString& name)
{
    const QString dir = qEnvironmentVariable("VP_UI_SNAPSHOT_DIR");
    if (!dir.isEmpty() && QDir().mkpath(dir))
        widget.grab().save(QDir(dir).filePath(name + ".png"));
}
}

class VideoPlayerUiTests final : public QObject
{
    Q_OBJECT
    KoreanWidgetTranslator translator;
    QTemporaryDir settings;
    std::unique_ptr<QTemporaryDir> data;
private slots:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true);
        QApplication::setOrganizationName({});
        QApplication::setApplicationName("VideoPlayerUiTests");
        QVERIFY(settings.isValid());
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
        qApp->installTranslator(&translator);
        Icons::loadFont();
        ThemeManager::load();
        ThemeManager::apply(*qApp);
    }

    void init()
    {
        const auto parent = QFileInfo(QStandardPaths::writableLocation(
            QStandardPaths::AppDataLocation)).absolutePath();
        QVERIFY(QDir().mkpath(parent));
        data = std::make_unique<QTemporaryDir>(parent + "/vp-ui-XXXXXX");
        QVERIFY(data->isValid());
        QApplication::setApplicationName(QFileInfo(data->path()).fileName());
        QCOMPARE(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation), data->path());
    }

    void initialScreenAndAudio()
    {
        QSettings().setValue("playback/volume", 15);
        QSettings().setValue("shortcuts/addFiles", "Ctrl+O");
        {
            MainWindow w;
            w.show();
            QCoreApplication::processEvents();
            auto* open = w.findChild<QAction*>("openFiles");
            auto* welcome = w.findChild<QPushButton*>("WelcomeOpen");
            auto* memo = w.findChild<QTextEdit*>();
            QVERIFY(open && welcome && memo);
            QCOMPARE(open->shortcut(), QKeySequence(QKeySequence::Open));
            QVERIFY(welcome->isVisible());
            QVERIFY(!memo->isEnabled());
            auto* mute = named<QPushButton>(w, "음소거");
            QVERIFY(mute);
            capture(w, "welcome");
            mute->click();
            QVERIFY(QSettings().value("playback/muted").toBool());
            QCOMPARE(QSettings().value("playback/volume").toInt(), 15);
        }
        MainWindow w;
        auto* volume = named<QSlider>(w, "볼륨");
        auto* unmute = named<QPushButton>(w, "음소거 해제 (15%)");
        QVERIFY(volume && unmute);
        QCOMPARE(volume->value(), 0);
        unmute->click();
        QCOMPARE(volume->value(), 15);
    }

    void playlistDensityAndSearch()
    {
        {
            DatabaseManager db;
            QVERIFY(db.initialize(data->filePath("videoplayer.db")));
            for (int i = 1; i <= 12; ++i)
            {
                const auto title = QStringLiteral("영상 %1 - 긴 제목의 촬영 기록.mp4").arg(i, 2, 10, QChar('0'));
                QVERIFY(db.addMediaFile(data->filePath(title)));
                QVERIFY(db.updateRating(i, 60 + i));
            }
        }
        MainWindow w;
        w.show();
        auto* list = named<QListView>(w, "재생목록");
        auto* search = named<QLineEdit>(w, "재생목록 제목 검색");
        auto* details = w.findChild<QPushButton*>("DetailsToggle");
        auto* grid = named<QPushButton>(w, "그리드 보기");
        QVERIFY(list && search && details && grid);
        w.resize(1280, 720);
        QCoreApplication::processEvents();
        QCOMPARE(list->model()->rowCount(), 12);
        QVERIFY(list->visualRect(list->model()->index(6, 0)).bottom() < list->viewport()->height());
        list->setCurrentIndex(list->model()->index(0, 0));
        capture(w, "library");
        details->click();
        QCoreApplication::processEvents();
        QVERIFY(w.findChild<QTextEdit*>()->isEnabled());
        capture(w, "details");
        details->click();
        grid->click();
        QCoreApplication::processEvents();
        QCOMPARE(list->viewMode(), QListView::IconMode);
        QVERIFY(list->gridSize().width() > 0);
        QVERIFY(list->gridSize().width() * 2 <= list->viewport()->width());
        capture(w, "grid");
        const auto first = list->model()->index(0, 0);
        const auto second = list->model()->index(1, 0);
        QCOMPARE(list->visualRect(first).top(), list->visualRect(second).top());
        QVERIFY(list->visualRect(first).right() < list->visualRect(second).left());
        search->setText("없음");
        QCOMPARE(list->model()->rowCount(), 0);
        search->clear();
        QCOMPARE(list->model()->rowCount(), 12);
        w.resize(980, 620);
        QCoreApplication::processEvents();
        capture(w, "compact");
        QCOMPARE(list->visualRect(first).top(), list->visualRect(second).top());
        QVERIFY(list->visualRect(first).right() < list->visualRect(second).left());
    }

    void miniModeReturnsToWindow()
    {
        MainWindow w;
        w.show();
        auto* mini = w.findChild<QAction*>("miniPlayer");
        auto* restore = w.findChild<QAction*>("exitFullscreen");
        QVERIFY(mini && restore);
        mini->trigger();
        QCoreApplication::processEvents();
        auto* back = named<QPushButton>(w, "창으로 복귀");
        QVERIFY(mini->isChecked());
        QVERIFY(back && back->isVisible() && !w.menuBar()->isVisible());
        capture(w, "mini");
        back->click();
        QVERIFY(!mini->isChecked());
        QVERIFY(w.menuBar()->isVisible());
        mini->trigger();
        QCOMPARE(restore->shortcut(), QKeySequence(Qt::Key_Escape));
        restore->trigger();
        QVERIFY(!mini->isChecked());
        QVERIFY(w.menuBar()->isVisible());
    }

    void optionsHaveScrollableSections()
    {
        OptionsDialog options({});
        options.setUpscaleMode(2);
        QCOMPARE(options.upscaleMode(), 2);
        auto* tabs = options.findChild<QTabWidget*>();
        QVERIFY(tabs);
        auto* buttons = options.findChild<QDialogButtonBox*>();
        QVERIFY(buttons);
        QCOMPARE(buttons->button(QDialogButtonBox::Ok)->text(), QString("확인"));
        QCOMPARE(buttons->button(QDialogButtonBox::Cancel)->text(), QString("취소"));
        QCOMPARE(tabs->count(), 5);
        QCOMPARE(tabs->tabText(tabs->currentIndex()), QString("일반"));
        options.show();
        options.resize(520, 380);
        for (int i = 0; i < 4; ++i)
        {
            tabs->setCurrentIndex(i);
            QCoreApplication::processEvents();
            auto* area = qobject_cast<QScrollArea*>(tabs->currentWidget());
            QVERIFY(area && area->widget());
            capture(options, QStringLiteral("options-%1").arg(i));
        }
    }

    void independentSheetContainsTwelveDifferentFrames()
    {
        // 100 frames of synthetic luminance. No external tools or user media.
        const QString path = data->filePath(QStringLiteral("색상 변화.y4m"));
        QFile source(path);
        QVERIFY(source.open(QIODevice::WriteOnly));
        source.write("YUV4MPEG2 W64 H36 F10:1 Ip A1:1 C420jpeg\n");
        for (int i = 0; i < 100; ++i)
        {
            source.write("FRAME\n");
            source.write(QByteArray(64 * 36, char(20 + 2*i)));
            source.write(QByteArray(64 * 36 / 2, char(128)));
        }
        source.close();
        IndexSheetGenerator job(path);
        job.start();
        QVERIFY(job.wait(30000));
        const auto sheet = QImage::fromData(job.jpeg());
        QCOMPARE(sheet.size(), QSize(1920, 96 + 3 * 270));
        int last = -1;
        for (int i = 0; i < 12; ++i)
        {
            const int value = sheet.pixelColor(240 + (i % 4) * 480, 96 + 135 + (i / 4) * 270).red();
            QVERIFY(value > last);
            last = value;
        }
    }
};

QTEST_MAIN(VideoPlayerUiTests)
#include "VideoPlayerUiTests.moc"
