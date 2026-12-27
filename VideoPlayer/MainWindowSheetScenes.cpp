#include "MainWindow.h"
#include "IndexSheetGenerator.h"
#include "MpvPlayerWidget.h"

#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace
{
QString sceneTime(double seconds)
{
    const auto ms = qRound64(seconds * 1000);
    return QStringLiteral("%1:%2:%3.%4")
        .arg(ms / 3600000, 2, 10, QChar('0')).arg(ms / 60000 % 60, 2, 10, QChar('0'))
        .arg(ms / 1000 % 60, 2, 10, QChar('0')).arg(ms % 1000, 3, 10, QChar('0'));
}

QImage makeCover(const QList<QImage>& scenes)
{
    if (scenes.isEmpty())
        return {};
    if (scenes.size() == 1)
        return scenes.front();
    const auto columns = int(std::ceil(std::sqrt(double(scenes.size()))));
    const auto rows = (int(scenes.size()) + columns - 1) / columns;
    const auto size = scenes.first().size();
    QImage result(columns * size.width(), rows * size.height(), QImage::Format_RGB32);
    if (result.isNull())
        return {};
    result.fill(Qt::black);
    QPainter painter(&result);
    for (int i = 0; i < scenes.size(); ++i)
        painter.drawImage(i % columns * size.width(), i / columns * size.height(), scenes[i]);
    painter.end();
    return result;
}
}

void MainWindow::showSheetScenes()
{
    if (!sheetTargetSelected() || m_currentItem->sheetPath.isEmpty())
        return;
    const auto item = *m_currentItem;
    const auto timing = SheetTiming::read(item.sheetPath, item.filePath);
    const QImage image(item.sheetPath);
    const int header = qRound(image.width() * 96.0 / 1920);
    const int width = image.width() / 4;
    const int height = (image.height() - header) / 3;
    if (image.isNull() || width < 1 || height < 1 || timing.invalid)
    {
        QMessageBox::warning(this, "장면 시트 오류",
            "시트 또는 시간 파일이 없거나 영상과 일치하지 않습니다. 시트를 새로 만들어 주세요.");
        return;
    }

    const bool legacy = timing.seconds.isEmpty();
    const double duration = isLoadedItem(item.id) ? m_mpvWidget->duration() : 0;
    const bool canSeek = !legacy || duration > 0;
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("장면 시트  ·  %1").arg(item.title));
    auto* layout = new QVBoxLayout(&dialog);
    auto* instruction = new QLabel("클릭하면 장면으로 이동합니다. 우클릭으로 북마크나 대표 이미지를 지정하세요.");
    instruction->setWordWrap(true);
    layout->addWidget(instruction);
    if (legacy || timing.estimated)
    {
        auto* note = new QLabel(!canSeek
            ? "기존 시트에 시간 정보가 없습니다. 영상을 먼저 재생하거나 시트를 새로 만들어 주세요."
            : "추정 시각을 포함합니다. 실제 장면과 차이가 있을 수 있습니다.");
        note->setWordWrap(true);
        layout->addWidget(note);
    }
    auto* scroll = new QScrollArea;
    auto* body = new QWidget;
    auto* grid = new QGridLayout(body);
    scroll->setWidget(body);
    scroll->setWidgetResizable(true);
    layout->addWidget(scroll);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    auto* combine = buttons->addButton("선택한 장면을 대표 이미지로", QDialogButtonBox::ActionRole);
    combine->setEnabled(false);
    combine->setAutoDefault(false);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    QList<QImage> cells;
    QList<QCheckBox*> checked;
    const auto valid = [this, &dialog, &item] {
        const auto current = m_db.getMediaById(item.id);
        if (sheetTargetSelected() && m_currentItem->id == item.id && current
            && current->filePath == item.filePath && current->sheetPath == item.sheetPath)
            return true;
        QMessageBox::warning(&dialog, "장면 변경", "항목이 변경되었습니다. 시트를 다시 여세요.");
        dialog.reject();
        return false;
    };
    const int count = legacy ? 12 : int(timing.seconds.size());
    for (int i = 0; i < count; ++i)
    {
        const auto cell = image.copy(i % 4 * width, header + i / 4 * height, width, height);
        cells.append(cell);
        const double position = legacy ? duration * (0.05 + 0.90 * i / 11.0) : timing.seconds[i];
        auto* scene = new QToolButton;
        scene->setIcon(QPixmap::fromImage(cell.scaled(186, 118, Qt::KeepAspectRatio, Qt::SmoothTransformation)));
        scene->setIconSize(QSize(186, 118));
        scene->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
        scene->setText(canSeek ? sceneTime(position) : QStringLiteral("장면 %1").arg(i + 1));
        scene->setToolTip(canSeek ? "이동 · 우클릭으로 북마크나 대표 이미지 지정" : "우클릭으로 대표 이미지 지정");
        const auto jump = [this, &dialog, &item, &valid, position, canSeek] {
            if (!canSeek)
            {
                QMessageBox::information(&dialog, "시간 정보 없음",
                    "영상을 먼저 재생하거나 시트를 새로 만들어 주세요.");
                return;
            }
            if (!valid())
                return;
            dialog.accept();
            if (isLoadedItem(item.id))
            {
                m_mpvWidget->seek(position);
                return;
            }
            const int row = m_playlistModel->rowForId(item.id);
            if (row < 0)
            {
                QMessageBox::information(this, "항목 숨겨짐", "검색 필터를 해제한 후 다시 시도하세요.");
                return;
            }
            if (!m_loadingItem || m_loadingItem->id != item.id)
                playItemAtRow(row);
            if (m_loadingItem && m_loadingItem->id == item.id)
                m_pendingResumePos = position;
        };
        connect(scene, &QToolButton::clicked, &dialog, jump);
        scene->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(scene, &QToolButton::customContextMenuRequested, &dialog,
            [this, &dialog, &item, &valid, scene, cell, position, canSeek, jump](QPoint point) {
                QMenu menu(&dialog);
                auto* play = menu.addAction("장면으로 이동");
                auto* mark = menu.addAction("이 위치에 북마크 추가");
                auto* cover = menu.addAction("대표 이미지로 지정");
                play->setEnabled(canSeek);
                mark->setEnabled(canSeek);
                auto* action = menu.exec(scene->mapToGlobal(point));
                if (!action || !valid())
                    return;
                if (action == play)
                    jump();
                else if (action == mark)
                {
                    if (m_db.addBookmark(item.id, position, QStringLiteral("")) < 0)
                        QMessageBox::warning(&dialog, "저장 실패", "북마크를 추가하지 못했습니다.");
                    else
                    {
                        refreshBookmarks();
                        scene->setText(sceneTime(position) + "  ★");
                    }
                }
                else if (action == cover)
                {
                    saveCover(item.id, cell);
                    dialog.accept();
                }
            });
        auto* select = new QCheckBox("표지에 포함");
        select->setAccessibleName(QStringLiteral("장면 %1 표지에 포함").arg(i + 1));
        checked.append(select);
        connect(select, &QCheckBox::toggled, &dialog, [combine, &checked] {
            combine->setEnabled(std::any_of(checked.cbegin(), checked.cend(),
                [](const auto* box) { return box->isChecked(); }));
        });
        grid->addWidget(scene, 2 * (i / 4), i % 4, Qt::AlignCenter);
        grid->addWidget(select, 2 * (i / 4) + 1, i % 4, Qt::AlignCenter);
    }
    connect(combine, &QPushButton::clicked, &dialog, [this, &dialog, &valid, &item, &checked, &cells] {
        if (!valid())
            return;
        QList<QImage> chosen;
        for (int i = 0; i < checked.size(); ++i)
            if (checked[i]->isChecked())
                chosen.append(cells[i]);
        saveCover(item.id, makeCover(chosen));
        dialog.accept();
    });
    dialog.resize(910, 700);
    dialog.exec();
}
