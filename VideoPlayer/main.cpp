#include <QApplication>
#include <QIcon>
#include <QStringList>
#include <QStyleFactory>
#include <QFileInfo>
#include <QPalette>
#include <QColor>
#include <QMessageBox>
#include <QTranslator>
#include <QStandardPaths>
#include <QDir>
#include <QFile>
#include <QTextStream>
#include <QDateTime>
#include <QMutex>
#include <stdexcept>

#include "MainWindow.h"
#include "SingleInstance.h"
#include "IconFont.h"
#include "ThemeManager.h"

// Releases use windeployqt --no-translations. Translate the stock Qt
// controls used by this Korean UI without depending on system .qm files.
class KoreanWidgetTranslator final : public QTranslator
{
public:
    bool isEmpty() const override { return false; }

    QString translate(const char* context, const char* source,
                      const char*, int) const override
    {
        const QLatin1StringView scope(context);
        if (scope != "QPlatformTheme" && scope != "QDialogButtonBox"
            && scope != "QMessageBox" && scope != "QKeySequenceEdit"
            && scope != "QColorDialog" && scope != "QLineEdit"
            && scope != "QWidgetTextControl")
            return {};

        static constexpr struct { const char* source; const char* label; } labels[] = {
            {"OK", "확인"}, {"Cancel", "취소"}, {"&Yes", "예(&Y)"}, {"&No", "아니요(&N)"},
            {"Yes", "예"}, {"No", "아니요"}, {"Retry", "다시 시도"}, {"Discard", "변경 사항 버리기"},
            {"Save", "저장"}, {"Open", "열기"}, {"Close", "닫기"}, {"Apply", "적용"},
            {"Reset", "초기화"}, {"Restore Defaults", "기본값 복원"},
            {"Show Details...", "자세히 보기…"}, {"Hide Details...", "세부 정보 숨기기"},
            {"Press shortcut", "단축키 입력"}, {"%1, ...", "%1, …"},
            {"&Undo", "실행 취소(&U)"}, {"&Redo", "다시 실행(&R)"},
            {"Cu&t", "잘라내기(&T)"}, {"&Copy", "복사(&C)"}, {"&Paste", "붙여넣기(&P)"},
            {"Delete", "삭제"}, {"Select All", "모두 선택"},
            {"&Basic colors", "기본 색(&B)"}, {"&Custom colors", "사용자 지정 색(&C)"},
            {"&Add to Custom Colors", "사용자 지정 색에 추가(&A)"},
            {"&Pick Screen Color", "화면에서 색 선택(&P)"},
            {"Cursor at %1, %2 Press ESC to cancel", "커서 위치 %1, %2  ·  Esc로 취소"},
            {"Hu&e:", "색상(&E)"}, {"&Sat:", "채도(&S)"}, {"&Val:", "명도(&V)"},
            {"&Red:", "빨강(&R)"}, {"&Green:", "초록(&G)"}, {"Bl&ue:", "파랑(&U)"},
            {"&HTML:", "색상 코드(&H)"}
        };
        for (const auto& entry : labels)
            if (qstrcmp(source, entry.source) == 0)
                return QString::fromUtf8(entry.label);
        return {};
    }
};

// ============================================================
// File-based message handler — captures qDebug/qWarning/qCritical
// even in Release GUI builds (where the console is not attached).
// Log is written to %APPDATA%\CustomMedia\VideoPlayer\app.log
// ============================================================
static QFile  g_logFile;
static QMutex g_logMutex;

static void fileMessageHandler(QtMsgType type,
                               const QMessageLogContext& /*ctx*/,
                               const QString& msg)
{
    QMutexLocker lock(&g_logMutex);
    if (!g_logFile.isOpen())
        return;

    QTextStream out(&g_logFile);
    const QString ts = QDateTime::currentDateTime()
                           .toString("yyyy-MM-dd HH:mm:ss.zzz");

    const char* level = "DBG";
    switch (type)
    {
    case QtWarningMsg:  level = "WRN"; break;
    case QtCriticalMsg: level = "CRT"; break;
    case QtFatalMsg:    level = "FTL"; break;
    default:            level = "DBG"; break;
    }

    out << ts << " [" << level << "] " << msg << "\n";
    out.flush();
}

// ============================================================
// Entry point
// ============================================================
int main(int argc, char* argv[])
{
    // High-DPI support (Qt6 enables this by default; explicit on Qt5)
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    QApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
#endif

    QApplication app(argc, argv);
    KoreanWidgetTranslator widgetTranslator;
    app.installTranslator(&widgetTranslator);

    app.setApplicationName("VideoPlayer");
    app.setOrganizationName("CustomMedia");
    app.setApplicationVersion("1.0.16");
    app.setWindowIcon(QIcon(QStringLiteral(":/app/icon.ico")));

    // ---- Resolve the file argument (argv[1]) to an absolute path now,
    //      while we still know the launch directory. Windows passes an
    //      absolute path via %1, but absolutising guards relative ones. ----
    QString openPath;
    {
        const QStringList args = app.arguments();
        if (args.size() > 1 && !args.at(1).isEmpty())
            openPath = QFileInfo(args.at(1)).absoluteFilePath();
    }

    const QString dataDir = QStandardPaths::writableLocation(
        QStandardPaths::AppLocalDataLocation);
    if (dataDir.isEmpty() || !QDir().mkpath(dataDir))
    {
        QMessageBox::critical(nullptr, "VideoPlayer", "앱 데이터 폴더를 만들 수 없습니다.");
        return EXIT_FAILURE;
    }
    SingleInstance instance(dataDir);
    switch (instance.start(openPath))
    {
    case SingleInstance::Result::Forwarded:
        return EXIT_SUCCESS;
    case SingleInstance::Result::Failed:
        QMessageBox::critical(nullptr, "VideoPlayer",
            "단일 실행을 시작하거나 기존 창에 요청을 전달하지 못했습니다.");
        return EXIT_FAILURE;
    case SingleInstance::Result::Primary:
        break;
    }

    // ---- Only the primary process rotates and writes the log ----
    {
        const QString logDir = QStandardPaths::writableLocation(
            QStandardPaths::AppDataLocation);
        QDir().mkpath(logDir);
        const QString logPath = logDir + "/app.log";
        const QString oldLogPath = logDir + "/app.log.1";
        constexpr qint64 maxLogBytes = 5 * 1024 * 1024;
        if (QFileInfo(logPath).size() >= maxLogBytes)
        {
            QFile::remove(oldLogPath);
            if (!QFile::rename(logPath, oldLogPath))
                QFile::remove(logPath);
        }
        g_logFile.setFileName(logPath);
        g_logFile.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text);
    }
    qInstallMessageHandler(fileMessageHandler);
    qDebug() << "=== VideoPlayer starting ===";
    qDebug() << "Qt version:" << qVersion();

    // ---- Load embedded icon font, then load + apply the active theme.
    //      ThemeManager substitutes the chosen palette + accent into the
    //      tokenized :/theme.qss template and sets a matching QPalette. ----
    Icons::loadFont();
    ThemeManager::load();
    ThemeManager::apply(app);

    try
    {
        MainWindow window;

        instance.attach(window);
        window.show();

        // File handed to us on the command line (this is the first instance).
        if (!openPath.isEmpty())
            window.openExternalFile(openPath);

        return app.exec();
    }
    catch (const std::exception& ex)
    {
        QMessageBox::critical(nullptr, "실행 오류", ex.what());
        return EXIT_FAILURE;
    }
}
