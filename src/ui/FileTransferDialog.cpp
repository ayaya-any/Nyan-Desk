#include "ui/FileTransferDialog.h"
#include "ui/fluent/FluentTheme.h"
#include "ui/fluent/Win11WindowHelper.h"

#include <QDateTime>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QMimeData>
#include <QPainter>
#include <QSplitter>
#include <QStandardPaths>
#include <QUrl>
#include <QVBoxLayout>

namespace nyandesk::ui {

FileTransferDialog::FileTransferDialog(FileTransferManager* manager, const QString& remoteHostName, QWidget* parent)
    : QDialog(parent), m_manager(manager) {
    setWindowTitle(QStringLiteral("文件传输 · %1").arg(remoteHostName));
    resize(980, 660);
    setAcceptDrops(true);

    const auto& pal = FluentTheme::instance().palette();

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(18, 16, 18, 16);
    root->setSpacing(12);

    auto* headerRow = new QHBoxLayout();
    auto* titleLbl = new QLabel(QStringLiteral("双向文件管理器 · %1").arg(remoteHostName), this);
    titleLbl->setFont(FluentTheme::subtitleFont());
    titleLbl->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
    headerRow->addWidget(titleLbl);
    headerRow->addStretch(1);
    auto* hintLbl = new QLabel(QStringLiteral("支持双击进入目录、拖拽本地文件直接上传，SHA-256 自动校验"), this);
    hintLbl->setFont(FluentTheme::captionFont());
    hintLbl->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textSecondary.name(QColor::HexArgb)));
    headerRow->addWidget(hintLbl);
    root->addLayout(headerRow);

    auto* vSplitter = new QSplitter(Qt::Vertical, this);
    vSplitter->setChildrenCollapsible(false);

    // ---- Dual Pane Browser ----
    auto* browserRowWidget = new QWidget(vSplitter);
    auto* browserRow = new QHBoxLayout(browserRowWidget);
    browserRow->setContentsMargins(0, 0, 0, 0);
    browserRow->setSpacing(12);

    auto setupTable = [](QTableWidget* tbl) {
        tbl->setColumnCount(3);
        tbl->setHorizontalHeaderLabels({QStringLiteral("名称"), QStringLiteral("大小"), QStringLiteral("修改时间")});
        tbl->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
        tbl->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        tbl->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
        tbl->verticalHeader()->setVisible(false);
        tbl->setSelectionBehavior(QAbstractItemView::SelectRows);
        tbl->setSelectionMode(QAbstractItemView::ExtendedSelection);
        tbl->setEditTriggers(QAbstractItemView::NoEditTriggers);
        tbl->setShowGrid(false);
    };

    // Left Pane: Local
    auto* localCard = new FluentCard(browserRowWidget);
    auto* localLay = new QVBoxLayout(localCard);
    localLay->setContentsMargins(12, 10, 12, 12);
    localLay->setSpacing(8);

    auto* localTop = new QHBoxLayout();
    auto* localTitle = new QLabel(QStringLiteral("本机文件"), localCard);
    localTitle->setFont(FluentTheme::bodyStrongFont());
    localTitle->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
    localTop->addWidget(localTitle);
    localTop->addStretch(1);
    auto* localUpBtn = new FluentButton({}, FluentButton::Subtle, localCard);
    localUpBtn->setCompact(true);
    localUpBtn->setIconGlyph(FluentIcon::Up);
    localUpBtn->setToolTip(QStringLiteral("返回上级目录"));
    auto* localDesktopBtn = new FluentButton(QStringLiteral("桌面"), FluentButton::Subtle, localCard);
    localDesktopBtn->setCompact(true);
    auto* uploadBtn = new FluentButton(QStringLiteral("上传 →"), FluentButton::Primary, localCard);
    uploadBtn->setCompact(true);
    uploadBtn->setIconGlyph(FluentIcon::Upload);
    localTop->addWidget(localUpBtn);
    localTop->addWidget(localDesktopBtn);
    localTop->addWidget(uploadBtn);
    localLay->addLayout(localTop);

    m_localPathEdit = new FluentLineEdit(localCard);
    m_localPathEdit->setPlaceholderText(QStringLiteral("输入本地路径并回车..."));
    localLay->addWidget(m_localPathEdit);

    m_localTable = new QTableWidget(localCard);
    setupTable(m_localTable);
    localLay->addWidget(m_localTable, 1);
    browserRow->addWidget(localCard, 1);

    // Right Pane: Remote
    auto* remoteCard = new FluentCard(browserRowWidget);
    auto* remoteLay = new QVBoxLayout(remoteCard);
    remoteLay->setContentsMargins(12, 10, 12, 12);
    remoteLay->setSpacing(8);

    auto* remoteTop = new QHBoxLayout();
    auto* remoteTitle = new QLabel(QStringLiteral("远端文件"), remoteCard);
    remoteTitle->setFont(FluentTheme::bodyStrongFont());
    remoteTitle->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
    remoteTop->addWidget(remoteTitle);
    remoteTop->addStretch(1);
    auto* remoteUpBtn = new FluentButton({}, FluentButton::Subtle, remoteCard);
    remoteUpBtn->setCompact(true);
    remoteUpBtn->setIconGlyph(FluentIcon::Up);
    remoteUpBtn->setToolTip(QStringLiteral("返回上级目录"));
    auto* remoteMkdirBtn = new FluentButton({}, FluentButton::Subtle, remoteCard);
    remoteMkdirBtn->setCompact(true);
    remoteMkdirBtn->setIconGlyph(FluentIcon::NewFolder);
    remoteMkdirBtn->setToolTip(QStringLiteral("在远端新建文件夹"));
    auto* remoteRefreshBtn = new FluentButton({}, FluentButton::Subtle, remoteCard);
    remoteRefreshBtn->setCompact(true);
    remoteRefreshBtn->setIconGlyph(FluentIcon::Refresh);
    remoteRefreshBtn->setToolTip(QStringLiteral("刷新远端目录"));
    auto* downloadBtn = new FluentButton(QStringLiteral("← 下载"), FluentButton::Primary, remoteCard);
    downloadBtn->setCompact(true);
    downloadBtn->setIconGlyph(FluentIcon::Download);
    remoteTop->addWidget(remoteUpBtn);
    remoteTop->addWidget(remoteMkdirBtn);
    remoteTop->addWidget(remoteRefreshBtn);
    remoteTop->addWidget(downloadBtn);
    remoteLay->addLayout(remoteTop);

    m_remotePathEdit = new FluentLineEdit(remoteCard);
    m_remotePathEdit->setPlaceholderText(QStringLiteral("远端路径（留空显示磁盘列表）..."));
    remoteLay->addWidget(m_remotePathEdit);

    m_remoteTable = new QTableWidget(remoteCard);
    setupTable(m_remoteTable);
    remoteLay->addWidget(m_remoteTable, 1);
    browserRow->addWidget(remoteCard, 1);

    vSplitter->addWidget(browserRowWidget);

    // ---- Transfer Queue Pane ----
    auto* queueCard = new FluentCard(vSplitter);
    auto* queueLay = new QVBoxLayout(queueCard);
    queueLay->setContentsMargins(12, 10, 12, 10);
    queueLay->setSpacing(6);

    auto* qTitle = new QLabel(QStringLiteral("传输队列"), queueCard);
    qTitle->setFont(FluentTheme::bodyStrongFont());
    qTitle->setStyleSheet(QStringLiteral("color: %1;").arg(pal.textPrimary.name(QColor::HexArgb)));
    queueLay->addWidget(qTitle);

    m_transferTable = new QTableWidget(queueCard);
    m_transferTable->setColumnCount(6);
    m_transferTable->setHorizontalHeaderLabels({
        QStringLiteral("方向"),
        QStringLiteral("文件名"),
        QStringLiteral("进度"),
        QStringLiteral("速率"),
        QStringLiteral("状态"),
        QStringLiteral("操作")
    });
    m_transferTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_transferTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_transferTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Fixed);
    m_transferTable->setColumnWidth(2, 150);
    m_transferTable->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    m_transferTable->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch);
    m_transferTable->horizontalHeader()->setSectionResizeMode(5, QHeaderView::ResizeToContents);
    m_transferTable->verticalHeader()->setVisible(false);
    m_transferTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_transferTable->setSelectionMode(QAbstractItemView::NoSelection);
    queueLay->addWidget(m_transferTable, 1);

    vSplitter->addWidget(queueCard);
    vSplitter->setSizes({440, 175});
    root->addWidget(vSplitter, 1);

    // Connections
    connect(localUpBtn, &QAbstractButton::clicked, this, [this]() { loadLocalDir(m_localParent); });
    connect(localDesktopBtn, &QAbstractButton::clicked, this, [this]() {
        loadLocalDir(QStandardPaths::writableLocation(QStandardPaths::DesktopLocation));
    });
    connect(m_localPathEdit, &QLineEdit::returnPressed, this, [this]() { loadLocalDir(m_localPathEdit->text()); });
    connect(uploadBtn, &QAbstractButton::clicked, this, &FileTransferDialog::uploadSelectedLocal);
    connect(m_localTable, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
        auto* item = m_localTable->item(row, 0);
        if (!item) return;
        if (item->data(Qt::UserRole + 1).toBool()) {
            loadLocalDir(item->data(Qt::UserRole).toString());
        } else {
            uploadSelectedLocal();
        }
    });

    connect(remoteUpBtn, &QAbstractButton::clicked, this, [this]() {
        if (m_manager) m_manager->requestRemoteList(m_remoteParent);
    });
    connect(remoteRefreshBtn, &QAbstractButton::clicked, this, &FileTransferDialog::refreshRemote);
    connect(remoteMkdirBtn, &QAbstractButton::clicked, this, &FileTransferDialog::createRemoteFolder);
    connect(downloadBtn, &QAbstractButton::clicked, this, &FileTransferDialog::downloadSelectedRemote);
    connect(m_remotePathEdit, &QLineEdit::returnPressed, this, [this]() {
        if (m_manager) m_manager->requestRemoteList(m_remotePathEdit->text().trimmed());
    });
    connect(m_remoteTable, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
        auto* item = m_remoteTable->item(row, 0);
        if (!item) return;
        if (item->data(Qt::UserRole + 1).toBool()) {
            if (m_manager) m_manager->requestRemoteList(item->data(Qt::UserRole).toString());
        } else {
            downloadSelectedRemote();
        }
    });

    if (m_manager) {
        connect(m_manager, &FileTransferManager::remoteListReceived, this, &FileTransferDialog::onRemoteListReceived);
        connect(m_manager, &FileTransferManager::remoteMkdirResult, this, [this](uint32_t, bool ok, const QString& err) {
            if (ok) {
                FluentToast::showMessage(this, QStringLiteral("远端文件夹创建成功"), FluentToast::Success);
                refreshRemote();
            } else {
                FluentToast::showMessage(this, err.isEmpty() ? QStringLiteral("创建文件夹失败") : err, FluentToast::Error);
            }
        });
        connect(m_manager, &FileTransferManager::transferUpdated, this, &FileTransferDialog::onTransferUpdated);
        connect(m_manager, &FileTransferManager::transferFinished, this, &FileTransferDialog::onTransferFinished);

        for (const auto& t : m_manager->tasks()) {
            onTransferUpdated(t);
        }
    }

    loadLocalDir(QStandardPaths::writableLocation(QStandardPaths::DesktopLocation));
    refreshRemote();
}

void FileTransferDialog::refreshRemote() {
    if (m_manager) {
        m_manager->requestRemoteList(m_remotePath);
    }
}

void FileTransferDialog::queueLocalUploads(const QStringList& localPaths) {
    if (!m_manager) return;
    int queued = 0;
    for (const QString& p : localPaths) {
        QFileInfo fi(p);
        if (fi.exists() && fi.isFile()) {
            if (m_manager->startUpload(fi.absoluteFilePath(), m_remotePath) != 0) {
                ++queued;
            }
        }
    }
    if (queued > 0) {
        FluentToast::showMessage(this, QStringLiteral("已加入 %1 个文件上传任务").arg(queued), FluentToast::Info);
    }
}

void FileTransferDialog::loadLocalDir(const QString& path) {
    const auto resp = FileTransferManager::listLocalDirectory(path);
    if (!resp.ok) {
        FluentToast::showMessage(this, resp.error, FluentToast::Error);
        return;
    }
    m_localPath = resp.currentPath;
    m_localParent = resp.parentPath;
    m_localPathEdit->setText(m_localPath);
    populateTable(m_localTable, resp.entries);
}

void FileTransferDialog::populateTable(QTableWidget* table, const QVector<RemoteFileEntry>& entries) {
    table->setRowCount(entries.size());
    for (int i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        const QString prefix = e.isDir ? QStringLiteral("📁 ") : QStringLiteral("📄 ");
        auto* nameItem = new QTableWidgetItem(prefix + e.name);
        nameItem->setData(Qt::UserRole, e.fullPath);
        nameItem->setData(Qt::UserRole + 1, e.isDir);
        auto* sizeItem = new QTableWidgetItem(e.isDir ? QStringLiteral("文件夹") : formatBytes(e.size));
        sizeItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        const QString timeStr = e.modifiedSecs > 0
                                    ? QDateTime::fromSecsSinceEpoch(e.modifiedSecs).toString(QStringLiteral("yyyy-MM-dd HH:mm"))
                                    : QStringLiteral("-");
        auto* timeItem = new QTableWidgetItem(timeStr);

        table->setItem(i, 0, nameItem);
        table->setItem(i, 1, sizeItem);
        table->setItem(i, 2, timeItem);
    }
}

void FileTransferDialog::onRemoteListReceived(const FileListResponseMsg& resp) {
    if (!resp.ok) {
        FluentToast::showMessage(this, resp.error.isEmpty() ? QStringLiteral("读取远端目录失败") : resp.error, FluentToast::Error);
        return;
    }
    m_remotePath = resp.currentPath;
    m_remoteParent = resp.parentPath;
    m_remotePathEdit->setText(m_remotePath);
    populateTable(m_remoteTable, resp.entries);
}

void FileTransferDialog::uploadSelectedLocal() {
    if (!m_manager) return;
    const auto rows = m_localTable->selectionModel()->selectedRows();
    QStringList paths;
    for (const auto& idx : rows) {
        auto* item = m_localTable->item(idx.row(), 0);
        if (item && !item->data(Qt::UserRole + 1).toBool()) {
            paths.push_back(item->data(Qt::UserRole).toString());
        }
    }
    if (paths.isEmpty()) {
        FluentToast::showMessage(this, QStringLiteral("请先在左侧选择至少一个本地文件"), FluentToast::Warning);
        return;
    }
    queueLocalUploads(paths);
}

void FileTransferDialog::downloadSelectedRemote() {
    if (!m_manager) return;
    const auto rows = m_remoteTable->selectionModel()->selectedRows();
    int count = 0;
    for (const auto& idx : rows) {
        auto* item = m_remoteTable->item(idx.row(), 0);
        if (item && !item->data(Qt::UserRole + 1).toBool()) {
            if (m_manager->startDownload(item->data(Qt::UserRole).toString(), m_localPath) != 0) {
                ++count;
            }
        }
    }
    if (count == 0) {
        FluentToast::showMessage(this, QStringLiteral("请先在右侧选择至少一个远端文件"), FluentToast::Warning);
    } else {
        FluentToast::showMessage(this, QStringLiteral("已开始下载 %1 个文件").arg(count), FluentToast::Info);
    }
}

void FileTransferDialog::createRemoteFolder() {
    if (!m_manager) return;
    if (m_remotePath.isEmpty()) {
        FluentToast::showMessage(this, QStringLiteral("请先进入远端具体盘符或目录"), FluentToast::Warning);
        return;
    }
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("新建远端文件夹"), QStringLiteral("文件夹名称："), QLineEdit::Normal, {}, &ok);
    if (ok && !name.trimmed().isEmpty()) {
        m_manager->requestRemoteMkdir(m_remotePath, name.trimmed());
    }
}

void FileTransferDialog::onTransferUpdated(const TransferTaskInfo& info) {
    int row = m_transferRows.value(info.transferId, -1);
    if (row < 0) {
        row = 0;
        m_transferTable->insertRow(0);
        // Shift existing row indices down
        for (auto it = m_transferRows.begin(); it != m_transferRows.end(); ++it) {
            it.value() += 1;
        }
        m_transferRows.insert(info.transferId, 0);

        m_transferTable->setItem(row, 0, new QTableWidgetItem());
        m_transferTable->setItem(row, 1, new QTableWidgetItem());
        auto* bar = new QProgressBar(m_transferTable);
        bar->setRange(0, 100);
        bar->setTextVisible(false);
        m_transferTable->setCellWidget(row, 2, bar);
        m_transferTable->setItem(row, 3, new QTableWidgetItem());
        m_transferTable->setItem(row, 4, new QTableWidgetItem());

        auto* cancelBtn = new FluentButton(QStringLiteral("取消"), FluentButton::Subtle, m_transferTable);
        cancelBtn->setCompact(true);
        const uint32_t tid = info.transferId;
        connect(cancelBtn, &QAbstractButton::clicked, this, [this, tid]() {
            if (m_manager) m_manager->cancelTransfer(tid);
        });
        m_transferTable->setCellWidget(row, 5, cancelBtn);
    }

    m_transferTable->item(row, 0)->setText(info.direction == TransferDirection::Upload ? QStringLiteral("↑ 上传") : QStringLiteral("↓ 下载"));
    m_transferTable->item(row, 1)->setText(info.fileName);

    if (auto* bar = qobject_cast<QProgressBar*>(m_transferTable->cellWidget(row, 2))) {
        const int pct = info.totalBytes > 0
                            ? static_cast<int>((info.transferredBytes * 100) / info.totalBytes)
                            : (info.state == TransferState::Completed ? 100 : 0);
        bar->setValue(std::clamp(pct, 0, 100));
    }

    const QString speedStr = info.speedBytesPerSec > 1024 * 1024
                                 ? QStringLiteral("%1 MB/s").arg(info.speedBytesPerSec / (1024.0 * 1024.0), 0, 'f', 2)
                                 : QStringLiteral("%1 KB/s").arg(info.speedBytesPerSec / 1024.0, 0, 'f', 1);
    m_transferTable->item(row, 3)->setText(info.state == TransferState::Active ? speedStr : QStringLiteral("-"));
    m_transferTable->item(row, 4)->setText(info.message);

    if (auto* btn = qobject_cast<QAbstractButton*>(m_transferTable->cellWidget(row, 5))) {
        const bool active = (info.state == TransferState::Active || info.state == TransferState::Pending);
        btn->setEnabled(active);
        btn->setVisible(active);
    }
}

void FileTransferDialog::onTransferFinished(uint32_t, bool ok, const QString& message) {
    FluentToast::showMessage(this, message, ok ? FluentToast::Success : FluentToast::Error);
    if (ok) {
        loadLocalDir(m_localPath);
        refreshRemote();
    }
}

QString FileTransferDialog::formatBytes(int64_t bytes) {
    if (bytes < 1024) return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024 * 1024) return QStringLiteral("%1 KB").arg(static_cast<double>(bytes) / 1024.0, 0, 'f', 1);
    if (bytes < 1024LL * 1024 * 1024) return QStringLiteral("%1 MB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0), 0, 'f', 2);
    return QStringLiteral("%1 GB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0), 0, 'f', 2);
}

void FileTransferDialog::showEvent(QShowEvent* event) {
    QDialog::showEvent(event);
    Win11WindowHelper::applyBackdrop(this, FluentTheme::instance().isDark(), BackdropMode::None);
}

void FileTransferDialog::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.fillRect(rect(), FluentTheme::instance().palette().windowSolidBg);
}

void FileTransferDialog::dragEnterEvent(QDragEnterEvent* event) {
    if (event->mimeData()->hasUrls()) {
        event->acceptProposedAction();
    }
}

void FileTransferDialog::dropEvent(QDropEvent* event) {
    QStringList paths;
    for (const QUrl& url : event->mimeData()->urls()) {
        if (url.isLocalFile()) {
            paths.push_back(url.toLocalFile());
        }
    }
    if (!paths.isEmpty()) {
        queueLocalUploads(paths);
        event->acceptProposedAction();
    }
}

} // namespace nyandesk::ui
