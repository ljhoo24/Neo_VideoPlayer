#include "MainWindow.h"
#include "PeoplePlan.h"

#include <QAction>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFutureWatcher>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMap>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QProgressDialog>
#include <QPushButton>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSettings>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QTreeWidget>
#include <QVBoxLayout>

void MainWindow::setupPeopleMenu(QMenu* menu)
{
    menu->addAction(tr("인물 필터 및 통계…"), this, &MainWindow::showPeopleFilter);
    m_shuffleAction = menu->addAction(tr("목록 무작위 재생"));
    m_shuffleAction->setCheckable(true);
    connect(m_shuffleAction, &QAction::toggled, this, [this](bool enabled) {
        m_shufflePlayed.clear();
        if (enabled)
            playShuffled();
    });
    auto* faceSort = menu->addMenu("FaceSort");
    auto* load = faceSort->addAction(tr("분석 결과 가져오기…"), this, [this] {
        const QString file = QFileDialog::getOpenFileName(this, tr("FaceSort 분석 결과"),
            QSettings().value("people/plan").toString(), tr("FaceSort 결과 (*.json)"));
        if (!file.isEmpty())
            importPeople(file);
    });
    auto* refresh = faceSort->addAction(tr("마지막 결과 다시 읽기"), this, [this] {
        importPeople(QSettings().value("people/plan").toString());
    });
    auto* analyze = faceSort->addAction(tr("목록의 미분류 영상 분석…"),
                                         this, &MainWindow::requestPeopleAnalysis);
    connect(faceSort, &QMenu::aboutToShow, this, [this, load, refresh, analyze] {
        const bool ready = m_db.isInitialized() && !m_peopleBusy && !m_importJob;
        load->setEnabled(ready && m_playlistModel->totalItemCount() > 0);
        refresh->setEnabled(load->isEnabled() && QSettings().contains("people/plan"));
        analyze->setEnabled(ready && m_playlistModel->rowCount() > 0);
    });
    connect(menu, &QMenu::aboutToShow, this, [this] {
        m_shuffleAction->setEnabled(m_playlistModel->rowCount() > 0 || m_shuffleAction->isChecked());
    });
    menu->addSeparator();
}

void MainWindow::playShuffled()
{
    const int count = m_playlistModel->rowCount();
    const auto& anchor = m_loadingItem ? m_loadingItem : m_playingItem;
    if (anchor && count > 1)
        m_shufflePlayed.insert(anchor->id);

    // Sample without replacement until the visible list has been exhausted.
    const auto pick = [this, count] {
        int selected = -1, candidates = 0;
        for (int row = 0; row < count; ++row)
        {
            const auto id = m_playlistModel->index(row)
                .data(static_cast<int>(PlaylistModel::MediaRole::Id)).toInt();
            if (!m_shufflePlayed.contains(id) && QRandomGenerator::global()->bounded(++candidates) == 0)
                selected = row;
        }
        return selected;
    };
    int next = pick();
    if (next < 0 && m_repeatMode == RepeatMode::All)
    {
        m_shufflePlayed.clear();
        if (anchor && count > 1)
            m_shufflePlayed.insert(anchor->id);
        next = pick();
    }
    if (next >= 0)
        playItemAtRow(next);
    else
        m_shuffleAction->setChecked(false);
}

void MainWindow::showPeopleFilter()
{
    if (!flushPendingMetaEdits())
        return;
    struct Totals
    {
        int count = 0;
        qint64 plays = 0, points = 0;
        int rated = 0;
    };
    QMap<QString, Totals> stats;
    int unclassified = 0;
    for (const auto& item : m_db.getAllMedia())
    {
        if (item.people.isEmpty())
            ++unclassified;
        for (const QString& name : item.people)
        {
            auto& s = stats[name];
            ++s.count;
            s.plays += item.playCount;
            if (item.rating > 0)
            {
                s.points += item.rating;
                ++s.rated;
            }
        }
    }
    QDialog dialog(this);
    dialog.setWindowTitle(tr("인물 필터 및 통계"));
    dialog.resize(560, 450);
    auto* layout = new QVBoxLayout(&dialog);
    auto* hint = new QLabel(stats.isEmpty()
        ? tr("재생목록 더보기에서 FaceSort 분석 결과를 가져오세요.")
        : tr("선택한 인물이 모두 등장하는 영상을 찾습니다. 통계는 전체 목록 기준입니다."));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    auto* search = new QLineEdit;
    search->setPlaceholderText(tr("인물 이름 찾기"));
    search->setAccessibleName(search->placeholderText());
    layout->addWidget(search);
    auto* list = new QTreeWidget;
    list->setRootIsDecorated(false);
    list->setHeaderLabels({tr("인물"), tr("영상"), tr("재생 횟수"), tr("평균 평점")});
    list->header()->setStretchLastSection(false);
    list->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
    list->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    list->setAccessibleName(tr("인물별 통계와 필터"));
    layout->addWidget(list, 1);
    const auto& active = m_playlistModel->peopleFilter();
    for (const auto& name : active)
        if (!stats.contains(name))
            stats.insert(name, Totals{});
    for (auto it = stats.cbegin(); it != stats.cend(); ++it)
    {
        const auto& s = it.value();
        auto* row = new QTreeWidgetItem(list, {it.key(), QString::number(s.count), QString::number(s.plays),
            s.rated ? QString::number(double(s.points) / s.rated, 'f', 1) : QStringLiteral("—")});
        row->setToolTip(0, it.key());
        row->setCheckState(0, active.contains(it.key()) ? Qt::Checked : Qt::Unchecked);
    }
    connect(search, &QLineEdit::textChanged, list, [list](const QString& text) {
        for (int i = 0; i < list->topLevelItemCount(); ++i)
        {
            auto* row = list->topLevelItem(i);
            row->setHidden(!row->text(0).contains(text.trimmed(), Qt::CaseInsensitive));
        }
    });
    auto* only = new QCheckBox(tr("미분류 영상만 보기 (%1개)").arg(unclassified));
    layout->addWidget(only);
    connect(only, &QCheckBox::toggled, list, &QWidget::setDisabled);
    connect(only, &QCheckBox::toggled, search, &QWidget::setDisabled);
    only->setChecked(m_playlistModel->unclassifiedOnly());
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("적용"));
    auto* clear = buttons->addButton(tr("인물 선택 해제"), QDialogButtonBox::ResetRole);
    connect(clear, &QPushButton::clicked, list, [only, list, search] {
        only->setChecked(false);
        search->clear();
        for (int i = 0; i < list->topLevelItemCount(); ++i)
            list->topLevelItem(i)->setCheckState(0, Qt::Unchecked);
    });
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    if (dialog.exec() != QDialog::Accepted)
        return;
    QStringList names;
    for (int i = 0; !only->isChecked() && i < list->topLevelItemCount(); ++i)
        if (list->topLevelItem(i)->checkState(0) == Qt::Checked)
            names.append(list->topLevelItem(i)->text(0));
    m_playlistModel->setPeopleFilter(names, only->isChecked());
    QSettings().setValue("filter/people", names);
    QSettings().setValue("filter/unclassified", only->isChecked());
}

void MainWindow::importPeople(const QString& path, std::shared_ptr<QTemporaryDir> request)
{
    if (m_peopleBusy || path.isEmpty())
        return;
    m_peopleBusy = true;
    auto* progress = new QProgressDialog(tr("분석 결과를 영상과 대조하는 중…"), tr("취소"), 0, 0, this);
    progress->setWindowModality(Qt::WindowModal);
    progress->show();
    auto* watcher = new QFutureWatcher<PeoplePlan>(this);
    connect(progress, &QProgressDialog::canceled, watcher, &QFutureWatcher<PeoplePlan>::cancel);
    connect(watcher, &QFutureWatcher<PeoplePlan>::finished, this,
            [this, progress, watcher, path, temporary = bool(request)] {
        m_peopleBusy = false;
        progress->hide();
        progress->deleteLater();
        watcher->deleteLater();
        if (watcher->isCanceled() || progress->wasCanceled())
            return;
        const auto plan = watcher->result();
        if (!plan.error.isEmpty())
        {
            QMessageBox::warning(this, "FaceSort", plan.error);
            return;
        }
        const auto summary = tr("변경 %1개 · 동일 %2개 · 건너뜀 %3개")
            .arg(plan.changes.size()).arg(plan.unchanged).arg(plan.skipped);
        if (plan.changes.isEmpty())
        {
            if (!temporary && plan.unchanged > 0)
                QSettings().setValue("people/plan", path);
            QMessageBox::information(this, "FaceSort", summary +
                tr("\n변경할 인물이 없습니다. 등록된 영상 경로와 분석 시점을 확인해 주세요."));
            return;
        }
        QMessageBox confirm(QMessageBox::Question, "FaceSort",
            summary + tr("\n\n기존 인물 정보 %1개를 교체합니다. 원본 파일은 이동하지 않습니다.\n적용할까요?")
                .arg(plan.replaced), QMessageBox::Yes | QMessageBox::No, this);
        confirm.setDefaultButton(QMessageBox::No);
        QStringList preview;
        for (const auto& change : plan.changes)
        {
            if (preview.size() == 100)
            {
                preview.append(tr("처음 100개만 표시합니다."));
                break;
            }
            preview.append(change.filePath + " → " + (change.people.isEmpty()
                           ? tr("미분류") : change.people.join(", ")));
        }
        confirm.setDetailedText(preview.join('\n'));
        if (confirm.exec() != QMessageBox::Yes)
            return;
        if (!m_db.updatePeople(plan.changes))
        {
            QMessageBox::warning(this, "FaceSort", tr("영상 목록이 변경되었거나 저장에 실패했습니다. 다시 시도해 주세요."));
            return;
        }
        if (!temporary)
            QSettings().setValue("people/plan", path);
        refreshPlaylist();
        statusBar()->showMessage(tr("인물 정보 저장 완료 · ") + summary, 7000);
    });
    auto promise = std::make_shared<QPromise<PeoplePlan>>();
    promise->start();
    watcher->setFuture(promise->future());
    QThreadPool::globalInstance()->start([promise, path, request, media = m_db.getAllMedia()] {
        // Keep the temporary directory alive through the asynchronous read.
        promise->addResult(readPeoplePlan(path, media, bool(request), *promise));
        promise->finish();
    });
}

void MainWindow::requestPeopleAnalysis()
{
    if (m_peopleBusy)
        return;
    QJsonArray paths;
    for (int i = 0; i < m_playlistModel->rowCount(); ++i)
    {
        const auto item = m_playlistModel->itemAt(i);
        if (item && item->people.isEmpty())
            paths.append(item->filePath);
    }
    if (paths.isEmpty())
    {
        QMessageBox::information(this, "FaceSort", tr("현재 목록에 미분류 영상이 없습니다."));
        return;
    }
    QSettings settings;
    const auto exe = QFileDialog::getOpenFileName(this, tr("FaceSort CLI 선택"),
        settings.value("people/cli", "facesort-cli.exe").toString(),
        tr("FaceSort CLI (facesort-cli.exe facesort.exe);;실행 파일 (*.exe);;모든 파일 (*)"));
    if (exe.isEmpty())
        return;
    if (QMessageBox::question(this, "FaceSort",
        tr("현재 목록의 미분류 영상 %1개 경로를 선택한 프로그램에 전달합니다.\n"
           "첫 실행 시 분석 모델을 내려받을 수 있습니다. 분석을 시작할까요?\n\n%2")
            .arg(paths.size()).arg(exe), QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
            != QMessageBox::Yes)
        return;
    auto folder = std::make_shared<QTemporaryDir>();
    QFile input(folder->filePath("request.json"));
    const auto data = QJsonDocument(QJsonObject{{"version", 1}, {"paths", paths}})
        .toJson(QJsonDocument::Compact);
    if (!folder->isValid() || !input.open(QIODevice::WriteOnly | QIODevice::NewOnly)
        || input.write(data) != data.size() || !input.flush())
    {
        QMessageBox::warning(this, "FaceSort", tr("분석 요청 파일을 만들지 못했습니다."));
        return;
    }
    input.close();
    settings.setValue("people/cli", exe);
    m_peopleBusy = true;
    const auto output = folder->filePath("people.json");
    auto* progress = new QProgressDialog(tr("FaceSort에서 분석 중…"), tr("취소"), 0, 0, this);
    auto* process = new QProcess(progress);
    process->setStandardErrorFile(QProcess::nullDevice());
    connect(progress, &QProgressDialog::canceled, process, &QProcess::kill);
    connect(process, &QProcess::readyReadStandardOutput, progress, [process, progress] {
        while (process->canReadLine())
        {
            const auto line = QString::fromUtf8(process->readLine()).trimmed();
            static const QRegularExpression ratio("^[0-9]+/[0-9]+$");
            if (ratio.match(line).hasMatch() && !progress->wasCanceled())
                progress->setLabelText(tr("FaceSort에서 분석 중 · %1").arg(line));
        }
    });
    auto done = [this, folder, output, progress](bool ok) {
        m_peopleBusy = false;
        progress->hide();
        progress->deleteLater();
        if (progress->wasCanceled())
            return;
        if (ok)
            importPeople(output, folder);
        else
            QMessageBox::warning(this, "FaceSort",
                tr("분석하지 못했습니다. analyze-list를 지원하는 FaceSort CLI와 영상 접근 권한을 확인해 주세요."));
    };
    connect(process, &QProcess::errorOccurred, this, [done](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            done(false);
    });
    connect(process, &QProcess::finished, this, [done](int code, QProcess::ExitStatus status) {
        done(status == QProcess::NormalExit && code == 0);
    });
    progress->show();
    process->start(exe, {"analyze-list", input.fileName(), output});
}
