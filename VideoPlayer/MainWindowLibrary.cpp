#include "MainWindow.h"

#include <QAction>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFutureWatcher>
#include <QHeaderView>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressDialog>
#include <QPushButton>
#include <QSet>
#include <QSignalBlocker>
#include <QStatusBar>
#include <QTableWidget>
#include <QThreadPool>
#include <QVBoxLayout>

namespace {
using namespace LibraryLinks;

template<typename T, typename Job, typename Finished>
void background(QWidget* parent, const QString& title, Job job, Finished finished)
{
    auto* dialog = new QProgressDialog(title, "취소", 0, 0, parent);
    dialog->setWindowTitle("파일 연결 관리");
    dialog->setWindowModality(Qt::WindowModal);
    dialog->setAutoReset(false);
    dialog->setAutoClose(false);
    auto* watcher = new QFutureWatcher<T>(dialog);
    QObject::connect(dialog, &QProgressDialog::canceled, watcher, &QFutureWatcher<T>::cancel);
    QObject::connect(watcher, &QFutureWatcher<T>::progressRangeChanged,
                     dialog, &QProgressDialog::setRange);
    QObject::connect(watcher, &QFutureWatcher<T>::progressValueChanged,
                     dialog, &QProgressDialog::setValue);
    QObject::connect(watcher, &QFutureWatcher<T>::progressTextChanged,
                     dialog, &QProgressDialog::setLabelText);
    QObject::connect(watcher, &QFutureWatcher<T>::finished, parent,
                     [dialog, watcher, finished = std::move(finished)] {
        dialog->hide();
        dialog->deleteLater();
        if (!watcher->isCanceled() && !dialog->wasCanceled())
            finished(watcher->future().takeResult());
    });

    auto promise = std::make_shared<QPromise<T>>();
    promise->start();
    const auto future = promise->future();
    QObject::connect(dialog, &QObject::destroyed, [pending = future]() mutable {
        if (!pending.isFinished())
            pending.cancel();
    });
    watcher->setFuture(future);
    dialog->show();
    QThreadPool::globalInstance()->start([promise, job = std::move(job)] {
        auto value = job(*promise);
        if (!promise->isCanceled())
            promise->addResult(std::move(value));
        promise->finish();
    });
}

QString pathLabel(const QString& path)
{
    return QDir::toNativeSeparators(path);
}

QString destinationKey(const Change& change)
{
#ifdef Q_OS_WIN
    return change.destination.toCaseFolded();
#else
    return change.destination;
#endif
}

QList<Change> chooseChanges(QWidget* parent, const Result& result, bool audit)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(audit ? "중복 영상 확인" : "파일 연결 미리보기");
    dialog.resize(audit ? 670 : 960, 450);
    auto* layout = new QVBoxLayout(&dialog);
    const QString summary = audit
        ? QString("지문 %1개 · 중복 %2그룹 · 누락 %3개 · 변경 또는 읽기 실패 %4개\n"
                  "영상별 용량과 SHA-256을 저장하면 이름이 바뀌어도 다시 찾을 수 있습니다.\n"
                  "중복 영상과 재생 기록은 각각 유지합니다.")
          .arg(result.changes.size()).arg(result.duplicates.size())
          .arg(result.unavailable).arg(result.rejected)
        : QString("연결 후보 %1개 · 제외 %2개\n"
                  "선택한 기록의 파일 경로만 바꿉니다. 원본과 평점, 메모, 북마크, 이어보기는 유지합니다.\n"
                  "SHA-256이 없는 후보는 같은 영상인지 직접 확인하세요.")
          .arg(result.changes.size()).arg(result.rejected);
    auto* description = new QLabel(summary, &dialog);
    description->setWordWrap(true);
    layout->addWidget(description);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, &dialog);
    auto* save = buttons->button(QDialogButtonBox::Save);
    buttons->button(QDialogButtonBox::Cancel)->setText("취소");
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    if (audit)
    {
        auto* list = new QPlainTextEdit(&dialog);
        list->setReadOnly(true);
        QStringList lines;
        for (int i = 0; i < result.duplicates.size(); ++i)
        {
            lines << QString("중복 그룹 %1").arg(i + 1);
            for (const auto& path : result.duplicates[i])
                lines << pathLabel(path);
            lines << "";
        }
        list->setPlainText(lines.isEmpty() ? "내용이 같은 영상이 없습니다." : lines.join('\n'));
        layout->addWidget(list);
        save->setText("지문 저장");
        save->setEnabled(!result.changes.isEmpty());
        layout->addWidget(buttons);
        if (dialog.exec() == QDialog::Accepted)
            return result.changes;
        return {};
    }

    auto* table = new QTableWidget(static_cast<int>(result.changes.size()), 3, &dialog);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setAlternatingRowColors(true);
    table->setTextElideMode(Qt::ElideMiddle);
    table->setHorizontalHeaderLabels({"적용 · 확인 근거", "현재 등록 경로", "새 파일 경로"});
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    table->verticalHeader()->hide();
    layout->addWidget(table);
    QHash<int, int> rowCount;
    QHash<QString, int> destCount;
    for (const auto& change : result.changes)
    {
        ++rowCount[change.source.id];
        ++destCount[destinationKey(change)];
    }
    const auto unique = [&](const Change& change) {
        return rowCount.value(change.source.id) == 1 && destCount.value(destinationKey(change)) == 1;
    };
    auto* details = new QPlainTextEdit(&dialog);
    details->setReadOnly(true);
    details->setMaximumHeight(80);
    layout->addWidget(details);
    for (int i = 0; i < result.changes.size(); ++i)
    {
        const auto& change = result.changes[i];
        auto* apply = new QTableWidgetItem(change.reason);
        apply->setFlags(Qt::ItemIsSelectable | Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
        apply->setCheckState(change.verified && unique(change) ? Qt::Checked : Qt::Unchecked);
        table->setItem(i, 0, apply);
        table->setItem(i, 1, new QTableWidgetItem(pathLabel(change.source.path)));
        table->setItem(i, 2, new QTableWidgetItem(pathLabel(change.destination)));
    }
    QObject::connect(table, &QTableWidget::currentCellChanged, &dialog, [=](int row) {
        if (row >= 0)
            details->setPlainText(table->item(row, 1)->text() + "\n→ " + table->item(row, 2)->text());
    });
    table->setCurrentCell(0, 0);
    const auto update = [&] {
        QSet<int> selected;
        QSet<QString> destinations;
        for (int i = 0; i < result.changes.size(); ++i)
        {
            if (table->item(i, 0)->checkState() != Qt::Checked)
                continue;
            const auto& change = result.changes[i];
            const auto dest = destinationKey(change);
            if (selected.contains(change.source.id) || destinations.contains(dest))
            {
                save->setText("경로당 하나만 선택하세요");
                save->setEnabled(false);
                return;
            }
            selected.insert(change.source.id);
            destinations.insert(dest);
        }
        save->setText(QString("선택한 %1개 연결").arg(selected.size()));
        save->setEnabled(!selected.isEmpty());
    };
    QObject::connect(table, &QTableWidget::itemChanged, &dialog, update);
    for (const bool select : {true, false})
    {
        auto* toggle = buttons->addButton(select ? "단일 후보 선택" : "모두 해제",
                                          QDialogButtonBox::ActionRole);
        QObject::connect(toggle, &QPushButton::clicked, &dialog, [&, select] {
            const QSignalBlocker blocker(table);
            for (int i = 0; i < result.changes.size(); ++i)
                table->item(i, 0)->setCheckState(select && unique(result.changes[i])
                    ? Qt::Checked : Qt::Unchecked);
            update();
        });
    }
    update();
    layout->addWidget(buttons);
    QList<Change> chosen;
    if (dialog.exec() == QDialog::Accepted)
        for (int i = 0; i < result.changes.size(); ++i)
            if (table->item(i, 0)->checkState() == Qt::Checked)
                chosen.append(result.changes[i]);
    return chosen;
}
} // namespace

void MainWindow::addFileLinkMenu(QMenu* parent)
{
    auto* menu = parent->addMenu("파일 연결 관리");
    const auto add = [this, menu](const QString& title, LibraryLinks::Mode mode) {
        auto* action = menu->addAction(title);
        connect(action, &QAction::triggered, this, [this, mode] { manageFileLinks(mode); });
        return action;
    };
    add("이동 이력 가져오기…", LibraryLinks::Mode::History);
    add("폴더에서 누락 영상 찾기…", LibraryLinks::Mode::Folder);
    add("이전 경로에서 다시 찾기…", LibraryLinks::Mode::Previous);
    auto* manual = add("선택한 누락 영상 직접 연결…", LibraryLinks::Mode::Manual);
    menu->addSeparator();
    add("중복 영상 확인 및 지문 저장…", LibraryLinks::Mode::Audit);
    connect(parent, &QMenu::aboutToShow, this, [this, menu, manual] {
        menu->setEnabled(m_db.isInitialized() && !m_importJob && !m_indexSheetJob &&
                         m_playlistModel->totalItemCount() > 0);
        manual->setEnabled(m_currentItem && currentPlaylistRow() >= 0);
    });
}

void MainWindow::manageFileLinks(LibraryLinks::Mode mode)
{
    using namespace LibraryLinks;
    if (m_importJob || m_indexSheetJob || !flushPendingMetaEdits())
        return;
    const int id = m_currentItem ? m_currentItem->id : 0;
    QString path;
    switch (mode)
    {
    case Mode::History:
        path = QFileDialog::getOpenFileName(this, "이동 이력 가져오기", {},
            "이동 이력 (*.jsonl *.sqlite3 *.sqlite *.db);;FileNameManager · FaceSort (*.jsonl);;"
            "PhotoFileManager (*.sqlite3 *.sqlite *.db)");
        break;
    case Mode::Folder:
        path = QFileDialog::getExistingDirectory(this, "누락 영상을 찾을 폴더");
        break;
    case Mode::Manual:
        if (!id)
            return;
        path = QFileDialog::getOpenFileName(this, "연결할 영상 선택", {},
                                             MediaImportJob::videoFileDialogFilter());
        break;
    case Mode::Audit:
        if (QMessageBox::question(this, "중복 영상 확인",
            "등록한 영상의 전체 내용을 읽어 SHA-256 지문을 계산합니다.\n"
            "네트워크 드라이브나 대용량 파일은 시간이 걸립니다. 시작할까요?",
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
            return;
        break;
    case Mode::Previous:
        break;
    }
    if (path.isEmpty() && mode != Mode::Audit && mode != Mode::Previous)
        return;
    background<Result>(this, "파일과 이동 이력을 확인하고 있습니다…",
        [rows = m_db.fileLinks(), mode, path, id](QPromise<Result>& work) {
            return scan(rows, mode, path, id, work);
        }, [this, mode](Result result) { reviewFileLinks(std::move(result), mode == Mode::Audit); });
}

void MainWindow::reviewFileLinks(LibraryLinks::Result result, bool audit)
{
    if (!result.error.isEmpty())
    {
        QMessageBox::warning(this, "이력 읽기 실패", result.error);
        return;
    }
    if (!audit && result.changes.isEmpty())
    {
        QMessageBox::information(this, "파일 연결 관리",
            QString("다시 연결할 영상이 없습니다. 제외한 후보 %1개\n"
                    "원본이 남아 있거나 이미 등록한 경로, 파일 크기나 지문이 다른 후보는 제외합니다.")
                .arg(result.rejected));
        return;
    }

    const auto chosen = chooseChanges(this, result, audit);
    if (chosen.isEmpty())
        return;
    background<bool>(this, "선택한 파일이 변경되지 않았는지 확인하고 있습니다…",
        [chosen](QPromise<bool>& work) { return LibraryLinks::stillCurrent(chosen, work); },
        [this, audit, chosen](bool current) {
            bool active = false;
            if (!audit)
                for (const auto& change : chosen)
                {
                    const auto id = change.source.id;
                    if ((m_playingItem && m_playingItem->id == id) ||
                        (m_loadingItem && m_loadingItem->id == id))
                        active = true;
                }
            if (m_importJob || m_indexSheetJob || active)
            {
                QMessageBox::warning(this, "연결 보류",
                    "해당 영상의 재생을 정지하고 파일 등록과 시트 생성이 끝난 뒤 다시 시도하세요.");
                return;
            }
            if (!flushPendingMetaEdits())
                return;
            if (!current || !m_db.applyFileLinks(chosen))
            {
                QMessageBox::warning(this, "저장 실패",
                    "파일 또는 등록 정보가 바뀌었거나 기록을 저장할 수 없습니다.\n"
                    "변경을 적용하지 않았습니다. 다시 검색하세요.");
                return;
            }
            if (!audit)
            {
                for (const auto& change : chosen)
                    if (!m_retryPath.isEmpty() && sameLocalPath(m_retryPath, change.source.path))
                        m_retryPath = change.destination;
                if (m_currentItem)
                    if (const auto item = m_db.getMediaById(m_currentItem->id))
                    {
                        m_currentItem = item;
                        loadCurrentItem(*item);
                    }
                refreshPlaylist();
            }
            statusBar()->showMessage((audit ? QString("영상 지문 %1개 저장 완료")
                                            : QString("영상 %1개 연결 완료")).arg(chosen.size()), 6000);
        });
}
