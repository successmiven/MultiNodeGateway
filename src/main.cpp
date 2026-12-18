#include <QApplication>
#include <QIcon>
#include <QTimer>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QSplitter>
#include <QTableWidget>
#include <QHeaderView>
#include <QGroupBox>
#include <QCheckBox>
#include <QComboBox>
#include <QLabel>
#include <QPushButton>
#include <QLineEdit>
#include <QSpinBox>
#include <QMessageBox>
#include <QFormLayout>
#include <QDialogButtonBox>
#include <QClipboard>
#include <QFrame>
#include <QFont>
#include <QDateTime>
#include <QThread>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QListWidget>
#include <QLocale>
#include <QPlainTextEdit>
#include <QSplitter>
#include <QDialog>
#include <QJsonParseError>
#include <QMenu>
#include <QAction>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QStackedWidget>
#include <functional>
#include <algorithm>
#include <chrono>
#include <thread>
#include <atomic>
#include <memory>
#include <mutex>
#include <functional>
#include <set>
#include <map>
#include <vector>
#include <string>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <cstdio>
#include "njson.hpp"
#include "../third_party/httplib.h"
#include "db.h"
#include "gateway.h"

static std::shared_ptr<Db> g_db;
static std::unique_ptr<Gateway> g_gw;

// NOTE: constructing a QLocale per call is comparatively expensive and these run
// for every visible row on each refresh, so use QDateTime::toString directly
// (the formats are purely numeric and locale-independent).
static QString fmtTime(int64_t t) {
    return QDateTime::fromSecsSinceEpoch(t).toString(QStringLiteral("MM-dd HH:mm:ss"));
}

// Wall-clock timestamp with seconds, used for "last request" and log details.
static QString fmtFullTime(int64_t ms) {
    return QDateTime::fromMSecsSinceEpoch(ms).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
}

// Compact number for token counts: 1234 -> "1.2K", 1_500_000 -> "1.5M".
// Exact counts stay plain so small numbers remain readable.
static QString fmtCount(qlonglong v) {
    if (v < 10000) return QString::number(v);
    if (v < 1000000) {
        double k = v / 1000.0;
        return (k < 100.0 ? QString::number(k, 'f', 1) : QString::number(k, 'f', 0)) + QStringLiteral("K");
    }
    double m = v / 1000000.0;
    return (m < 10.0 ? QString::number(m, 'f', 2)
                     : (m < 100.0 ? QString::number(m, 'f', 1) : QString::number(m, 'f', 0)))
           + QStringLiteral("M");
}

// Settings come from the DB and could be malformed; never let stoi throw.
static int toInt(const std::string& s, int def) {
    try {
        size_t used = 0;
        int v = std::stoi(s, &used);
        return used == s.size() ? v : def;
    } catch (...) {
        return def;
    }
}

// ─── Node Edit Dialog ───────────────────────────────────────────────
struct NodeDialog : public QDialog {
    QLineEdit* nameEdit = new QLineEdit;
    QLineEdit* urlEdit  = new QLineEdit;
    QLineEdit* keyEdit  = new QLineEdit;
    QComboBox* protoBox = new QComboBox;
    QLineEdit* pubNameEdit = new QLineEdit;
    QLineEdit* headersEdit = new QLineEdit;
    QSpinBox*  prioSpin = new QSpinBox;
    QCheckBox* enabledBox = new QCheckBox;
    QListWidget* modelList = new QListWidget;
    QLineEdit* modelEdit = new QLineEdit;
    QPushButton* probeBtn = new QPushButton(QStringLiteral("\u81EA\u52A8\u63A2\u6D4B\u6A21\u578B"));
    QLabel* probeStatus = new QLabel;
    int nodeId_ = 0;

    explicit NodeDialog(Node n, QWidget* parent) : QDialog(parent) {
        setWindowTitle(n.id > 0 ? QStringLiteral("\u7F16\u8F91\u8282\u70B9") : QStringLiteral("\u65B0\u589E\u8282\u70B9"));
        resize(620, 520);
        setMinimumWidth(560);

        auto* f = new QFormLayout(this);
        f->setContentsMargins(20, 16, 20, 16);
        f->setSpacing(10);

        nameEdit->setPlaceholderText(QStringLiteral("\u4F8B\u5982: \u6211\u7684OpenAI\u8282\u70B9"));
        urlEdit->setPlaceholderText("http://127.0.0.1:11435/v1");
        keyEdit->setPlaceholderText("(optional)");
        keyEdit->setEchoMode(QLineEdit::Password);
        pubNameEdit->setPlaceholderText(QStringLiteral("\u5BA2\u6237\u7AEF\u53EF\u89C1\u7684\u6A21\u578B\u540D\uFF0C\u7559\u7A7A\u5219\u540C\u4E0A\u6E38\u540D"));
        headersEdit->setPlaceholderText(QStringLiteral("{\"X-Custom\":\"v\"}"));
        prioSpin->setRange(0, 9999);
        enabledBox->setChecked(true);

        // Node wire protocol. Anthropic nodes are addressed at
        // {base}/v1/messages and authenticated with x-api-key.
        protoBox->addItem(QStringLiteral("OpenAI  (chat/completions, responses)"), "openai");
        protoBox->addItem(QStringLiteral("Anthropic  (/v1/messages)"), "anthropic");
        protoBox->setToolTip(QStringLiteral(
            "\u9009\u4E0A\u6E38\u8BF4\u7684\u534F\u8BAE\u3002\n"
            "Anthropic: \u8BF7\u6C42 {base}/v1/messages\uFF0C\u9274\u6743\u7528 x-api-key\u3002\n"
            "\u4F8B: https://api.deepseek.com/anthropic"));

        f->addRow(QStringLiteral("\u534F\u8BAE"), protoBox);
        f->addRow(QStringLiteral("\u540D\u79F0 *"), nameEdit);
        f->addRow(QStringLiteral("Base URL *"), urlEdit);
        f->addRow(QStringLiteral("API Key"), keyEdit);
        f->addRow(QStringLiteral("\u989D\u5916\u8BF7\u6C42\u5934 (JSON)"), headersEdit);
        f->addRow(QStringLiteral("\u4F18\u5148\u7EA7 (\u8D8A\u5C0F\u8D8A\u5148)"), prioSpin);
        f->addRow("", enabledBox);

        // Model section
        modelList->setMaximumHeight(140);
        modelList->setMinimumHeight(80);
        modelList->setSelectionMode(QAbstractItemView::SingleSelection);
        modelList->setStyleSheet("QListWidget { border: 1px solid #555; border-radius: 4px; } QListWidget::item:selected { background: #3498db; color: white; }");
        modelEdit->setPlaceholderText(QStringLiteral("\u4E0A\u6E38\u771F\u5B9E\u6A21\u578B\u540D..."));

        auto* modelContainer = new QWidget;
        auto* mcLay = new QVBoxLayout(modelContainer);
        mcLay->setContentsMargins(0,0,0,0);
        mcLay->setSpacing(4);
        auto* modelLabel = new QLabel(QStringLiteral("\u53EF\u7528\u6A21\u578B (\u70B9\u51FB\u9009\u62E9):"));
        modelLabel->setStyleSheet("font-weight:bold;");
        mcLay->addWidget(modelLabel);
        mcLay->addWidget(modelList);
        mcLay->addWidget(modelEdit);
        mcLay->addWidget(new QLabel(QStringLiteral("\u5BA2\u6237\u7AEF\u53EF\u89C1\u540D (\u7559\u7A7A = \u4E0E\u4E0A\u6E38\u540C\u540D):")));
        mcLay->addWidget(pubNameEdit);
        f->addRow(QStringLiteral("\u6A21\u578B"), modelContainer);

        auto* probeRow = new QHBoxLayout;
        probeBtn->setStyleSheet("padding:6px 14px; font-weight:bold; background:#2d6da4; color:white; border:none; border-radius:4px;");
        probeStatus->setStyleSheet("color:#aaa;");
        probeRow->addWidget(probeBtn);
        probeRow->addWidget(probeStatus);
        probeRow->addStretch();
        f->addRow("", probeRow);

        connect(probeBtn, &QPushButton::clicked, this, [this]() { probeModels(); });
        connect(modelList, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
            modelEdit->setText(item->text());
        });

        if (n.id > 0) {
            nodeId_ = n.id;
            nameEdit->setText(QString::fromStdString(n.name));
            urlEdit->setText(QString::fromStdString(n.baseUrl));
            keyEdit->setText(QString::fromStdString(n.apiKey));
            headersEdit->setText(QString::fromStdString(n.extraHeaders));
            prioSpin->setValue(n.priority);
            enabledBox->setChecked(n.enabled);
            int pi = protoBox->findData(QString::fromStdString(n.protocol));
            protoBox->setCurrentIndex(pi >= 0 ? pi : 0);
            loadModels();
        } else {
            prioSpin->setValue(100);
        }

        auto* btns = new QHBoxLayout;
        btns->addStretch();
        QPushButton* ok = new QPushButton(QStringLiteral("\u4FDD\u5B58"));
        QPushButton* cancel = new QPushButton(QStringLiteral("\u53D6\u6D88"));
        ok->setDefault(true);
        connect(ok, &QPushButton::clicked, this, [this]() {
            if (!valid()) {
                QMessageBox::warning(this, "", QStringLiteral("\u540D\u79F0\u548C Base URL \u4E0D\u80FD\u4E3A\u7A7A"));
                return;
            }
            accept();
        });
        connect(cancel, &QPushButton::clicked, this, [this]() { reject(); });
        btns->addWidget(ok);
        btns->addWidget(cancel);
        f->addRow("", btns);
    }

    bool valid() const {
        return !nameEdit->text().trimmed().isEmpty() && !urlEdit->text().trimmed().isEmpty();
    }

    Node result() const {
        Node n;
        n.id = nodeId_;
        n.name = nameEdit->text().trimmed().toStdString();
        n.baseUrl = urlEdit->text().trimmed().toStdString();
        n.apiKey = keyEdit->text().toStdString();
        n.extraHeaders = headersEdit->text().trimmed().isEmpty()
                             ? "{}" : headersEdit->text().trimmed().toStdString();
        n.priority = prioSpin->value();
        n.enabled = enabledBox->isChecked();
        n.protocol = protoBox->currentData().toString().toStdString();
        if (n.protocol.empty()) n.protocol = "openai";
        return n;
    }

    std::string selectedModel() const {
        return modelEdit->text().trimmed().toStdString();
    }

    // Public name shown to clients; defaults to the upstream model name.
    std::string publicName() const {
        std::string p = pubNameEdit->text().trimmed().toStdString();
        return p.empty() ? selectedModel() : p;
    }

private:
    void loadModels() {
        auto maps = g_db->listModelMaps();
        for (auto& m : maps) {
            if (m.nodeId == nodeId_) {
                modelList->addItem(QString::fromStdString(m.upstreamModel));
                modelEdit->setText(QString::fromStdString(m.upstreamModel));
                pubNameEdit->setText(QString::fromStdString(m.publicName));
            }
        }
        if (modelList->count() > 0) modelList->setCurrentRow(0);
    }

    void probeModels() {
        std::string url = urlEdit->text().trimmed().toStdString();
        if (url.empty()) { probeStatus->setText(QStringLiteral("\u8BF7\u5148\u586B\u5199 Base URL")); return; }
        probeBtn->setEnabled(false);
        probeStatus->setText(QStringLiteral("\u6B63\u5728\u63A2\u6D4B..."));
        QApplication::processEvents();

        // Reuse the gateway's URL parsing / client factory so https:// nodes are
        // probed over TLS too (a plain httplib::Client would fail with
        // "The plain HTTP request was sent to HTTPS port").
        UrlParts up = splitUrl(url);
        auto cliPtr = makeClient(up);
        if (!cliPtr || !cliPtr->is_valid()) {
            probeStatus->setText(QStringLiteral("Base URL \u65E0\u6548"));
            probeBtn->setEnabled(true);
            return;
        }
        httplib::ClientImpl& cli = *cliPtr;
        cli.set_connection_timeout(8, 0);
        cli.set_read_timeout(20, 0);
        cli.set_follow_location(true);

        std::string key = keyEdit->text().toStdString();
        bool isAnthropic = (protoBox->currentData().toString() == "anthropic");
        httplib::Headers h;
        if (!key.empty()) {
            if (isAnthropic) {
                h.emplace("x-api-key", key);
                h.emplace("anthropic-version", "2023-06-01");
            } else {
                h.emplace("Authorization", "Bearer " + key);
            }
        }
        // Anthropic endpoints have no /models; probe /v1/messages with a
        // minimal body instead and just report whether it is reachable.
        std::string probePath = up.basePath + "/models";
        httplib::Result res(nullptr, httplib::Error::Success);
        if (isAnthropic) {
            std::string base = up.basePath;
            if (base.find("/v") == std::string::npos) base += "/v1";
            nlohmann::json probe = {
                {"model", modelEdit->text().trimmed().isEmpty()
                              ? std::string("claude-3-5-haiku-latest")
                              : modelEdit->text().trimmed().toStdString()},
                {"max_tokens", 1},
                {"messages", nlohmann::json::array({ {{"role","user"},{"content","hi"}} })},
            };
            res = cli.Post(base + "/messages", h, probe.dump(), "application/json");
        } else {
            res = cli.Get(probePath, h);
        }

        std::vector<std::string> models;
        if (res && res->status == 200) {
            try {
                auto j = nlohmann::json::parse(res->body);
                if (j.contains("data") && j["data"].is_array()) {
                    for (auto& m : j["data"]) {
                        if (m.contains("id") && m["id"].is_string())
                            models.push_back(m["id"].get<std::string>());
                    }
                }
            } catch (...) {}
        }

        modelList->clear();
        for (auto& m : models) modelList->addItem(QString::fromStdString(m));
        if (isAnthropic) {
            // Anthropic has no model-list endpoint; a reachable /v1/messages
            // means the URL, key and protocol are right.
            if (res && (res->status == 200 || res->status == 400)) {
                probeStatus->setText(QStringLiteral("\u8FDE\u63A5\u6210\u529F\uFF08Anthropic\uFF09\uFF0C"
                                                    "\u8BF7\u624B\u52A8\u586B\u5199\u6A21\u578B\u540D"));
            } else if (!res) {
                probeStatus->setText(QStringLiteral("\u8FDE\u63A5\u5931\u8D25"));
            } else {
                probeStatus->setText(QStringLiteral("\u8FDE\u63A5\u5931\u8D25 (HTTP %1)").arg(res->status));
            }
            probeBtn->setEnabled(true);
            return;
        }
        if (models.empty()) {
            QString why = QStringLiteral("\u672A\u627E\u5230\u6A21\u578B\uFF0C\u53EF\u624B\u52A8\u8F93\u5165");
            if (!res) why += QStringLiteral(" (\u8FDE\u63A5\u5931\u8D25)");
            else if (res->status != 200) why += QStringLiteral(" (HTTP %1)").arg(res->status);
            probeStatus->setText(why);
        } else {
            probeStatus->setText(QStringLiteral("\u5DF2\u53D1\u73B0 %1 \u4E2A\u6A21\u578B").arg(models.size()));
            modelList->setCurrentRow(0);
            modelEdit->setText(modelList->item(0)->text());
        }
        probeBtn->setEnabled(true);
    }
};
// ─── Main Window ────────────────────────────────────────────────────
struct MainWindow : public QWidget {
    QPushButton* startBtn = nullptr;
    QLabel* statusDot = nullptr;
    QLabel* statusLabel = nullptr;
    QLineEdit* keyEdit = nullptr;
    QSpinBox* portSpin = nullptr;

    QTableWidget* nodeTable = nullptr;
    QTableWidget* logTable = nullptr;

    QTimer* refreshTimer = nullptr;
    bool running_ = false;
    bool settingsLoaded_ = false;
    std::string loadedKey_;
    std::vector<RequestLog> cachedLogs;   // backs the log table + detail dialog

    // Per-row content signatures so refresh() only touches cells that actually
    // changed. Rebuilding every cell each tick allocated ~1400 QTableWidgetItems
    // per second and made the window stutter while dragging.
    std::vector<QString> nodeRowSig_;
    std::vector<QString> logRowSig_;
    std::vector<int64_t> logRowIds_;

    explicit MainWindow(QWidget* parent) : QWidget(parent) {
        setWindowTitle(QStringLiteral("MultiNode Gateway \u2014 \u591A\u8282\u70B9\u4E2D\u8F6C"));
        resize(1280, 750);
        setMinimumSize(960, 560);

        auto* root = new QVBoxLayout(this);
        root->setContentsMargins(12, 10, 12, 10);
        root->setSpacing(8);

        // Top bar
        auto* topBar = new QHBoxLayout;
        startBtn = new QPushButton(QStringLiteral("\u25B6 \u542F\u52A8\u670D\u52A1"));
        startBtn->setStyleSheet("font-weight:bold; min-width:130px; padding:6px 12px;");
        topBar->addWidget(startBtn);
        statusDot = new QLabel;
        statusDot->setFixedSize(12, 12);
        statusDot->setStyleSheet("background:#e74c3c; border-radius:6px;");
        statusLabel = new QLabel(QStringLiteral("\u5DF2\u505C\u6B62"));
        topBar->addWidget(statusDot);
        topBar->addWidget(statusLabel);
        topBar->addStretch();
        topBar->addWidget(new QLabel(QStringLiteral("\u7AEF\u53E3:")));
        portSpin = new QSpinBox;
        portSpin->setRange(1, 65535);
        portSpin->setValue(8787);
        topBar->addWidget(portSpin);
        topBar->addWidget(new QLabel(QStringLiteral("Key:")));
        keyEdit = new QLineEdit;
        keyEdit->setPlaceholderText("(optional)");
        keyEdit->setMaximumWidth(180);
        topBar->addWidget(keyEdit);
        root->addLayout(topBar);

        // Node table
        auto* nodeTitle = new QLabel(QStringLiteral("<b>\u8282\u70B9\u5217\u8868</b>"));
        root->addWidget(nodeTitle);

        nodeTable = new QTableWidget;
        nodeTable->setColumnCount(8);
        nodeTable->setHorizontalHeaderLabels({
            QStringLiteral("#"), QStringLiteral("\u540D\u79F0"),
            QStringLiteral("\u534F\u8BAE"),
            QStringLiteral("Base URL"), QStringLiteral("\u6A21\u578B"),
            QStringLiteral("\u672C\u8282\u70B9 Token (\u8F93\u5165/\u8F93\u51FA)"),
            QStringLiteral("\u6700\u540E\u8BF7\u6C42"),
            QStringLiteral("\u72B6\u6001")
        });
        nodeTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Fixed);
        nodeTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Interactive);
        nodeTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Fixed);
        nodeTable->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
        nodeTable->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch);
        nodeTable->horizontalHeader()->setSectionResizeMode(5, QHeaderView::Fixed);
        nodeTable->horizontalHeader()->setSectionResizeMode(6, QHeaderView::Fixed);
        nodeTable->horizontalHeader()->setSectionResizeMode(7, QHeaderView::Fixed);
        nodeTable->setColumnWidth(0, 36);
        nodeTable->setColumnWidth(1, 110);
        nodeTable->setColumnWidth(2, 85);
        nodeTable->setColumnWidth(5, 160);
        nodeTable->setColumnWidth(6, 165);
        nodeTable->setColumnWidth(7, 100);
        nodeTable->verticalHeader()->setVisible(false);
        nodeTable->setSelectionBehavior(QAbstractItemView::SelectRows);
        nodeTable->setSelectionMode(QAbstractItemView::SingleSelection);
        nodeTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
        root->addWidget(nodeTable, 1);

        // Node buttons
        auto* nodeBtns = new QHBoxLayout;
        auto* addBtn = new QPushButton(QStringLiteral("+ \u65B0\u589E\u8282\u70B9"));
        auto* delBtn = new QPushButton(QStringLiteral("\u5220\u9664\u9009\u4E2D"));
        auto* reloadBtn = new QPushButton(QStringLiteral("\u91CD\u65B0\u52A0\u8F7D"));
        nodeBtns->addWidget(addBtn);
        nodeBtns->addWidget(delBtn);
        nodeBtns->addWidget(reloadBtn);
        nodeBtns->addStretch();
        root->addLayout(nodeBtns);

        connect(addBtn, &QPushButton::clicked, this, [this]() { addNode(); });
        connect(delBtn, &QPushButton::clicked, this, [this]() { deleteNode(); });
        connect(reloadBtn, &QPushButton::clicked, this, [this]() { if (g_gw) g_gw->reloadNodes(); refresh(); });
        connect(nodeTable, &QTableWidget::cellDoubleClicked, this, [this](int row, int) { editNode(row); });

        connect(startBtn, &QPushButton::clicked, this, [this]() { toggleService(); });
        connect(portSpin, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int) { saveSettings(); });
        connect(keyEdit, &QLineEdit::editingFinished, this, [this]() { saveSettings(); });

        // Log table
        auto* logTitle = new QLabel(QStringLiteral("<b>\u8BF7\u6C42\u65E5\u5FD7</b>  <span style='color:#888'>(\u53CC\u51FB\u4EFB\u610F\u884C\u67E5\u770B\u8F6C\u53D1\u8BE6\u60C5)</span>"));
        root->addWidget(logTitle);
        logTable = new QTableWidget;
        logTable->setColumnCount(7);
        logTable->setHorizontalHeaderLabels({
            QStringLiteral("\u65F6\u95F4"), QStringLiteral("\u5BA2\u6237\u7AEF\u6A21\u578B"),
            QStringLiteral("\u5B9E\u9645\u6A21\u578B"), QStringLiteral("\u8282\u70B9"),
            QStringLiteral("\u72B6\u6001"), QStringLiteral("Tokens"),
            QStringLiteral("\u8BE6\u60C5")
        });
        logTable->horizontalHeader()->setSectionResizeMode(6, QHeaderView::Stretch);
        logTable->setColumnWidth(0, 140);
        logTable->setColumnWidth(1, 140);
        logTable->setColumnWidth(2, 140);
        logTable->setColumnWidth(3, 130);
        logTable->setColumnWidth(4, 70);
        logTable->setColumnWidth(5, 110);
        logTable->verticalHeader()->setVisible(false);
        logTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
        logTable->setSelectionBehavior(QAbstractItemView::SelectRows);
        logTable->setSelectionMode(QAbstractItemView::SingleSelection);
        root->addWidget(logTable, 1);
        connect(logTable, &QTableWidget::cellDoubleClicked, this, [this](int row, int) { showLogDetail(row); });
        connect(logTable, &QTableWidget::cellClicked, this, [this](int row, int col) {
            // Single click on the last column ("详情") opens the viewer too, so the
            // detail is reachable without knowing about the double-click shortcut.
            if (col == logTable->columnCount() - 1) showLogDetail(row);
        });
        // Right-click: delete the selected row, or clear the whole log.
        logTable->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(logTable, &QTableWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
            int row = logTable->rowAt(pos.y());
            QMenu menu(this);
            QAction* del = menu.addAction(QStringLiteral("\u5220\u9664\u8FD9\u6761\u8BB0\u5F55"));
            del->setEnabled(row >= 0 && row < (int)cachedLogs.size());
            menu.addSeparator();
            QAction* clr = menu.addAction(QStringLiteral("\u6E05\u7A7A\u5168\u90E8\u65E5\u5FD7"));
            QAction* chosen = menu.exec(logTable->viewport()->mapToGlobal(pos));
            if (!chosen) return;
            if (chosen == del) {
                int64_t id = cachedLogs[row].id;
                g_db->removeRequest(id);
                refresh();
            } else if (chosen == clr) {
                if (QMessageBox::question(this, "", QStringLiteral("\u786E\u5B9A\u6E05\u7A7A\u5168\u90E8\u8BF7\u6C42\u65E5\u5FD7\uFF1F"))
                        == QMessageBox::Yes) {
                    g_db->clearRequests();
                    refresh();
                }
            }
        });

        loadSettings();

        refreshTimer = new QTimer(this);
        connect(refreshTimer, &QTimer::timeout, this, [this]() { refresh(); });
        refreshTimer->start(1000);
        refresh();
        setRunningUi(false, QString());
    }

    // ── settings persistence ────────────────────────────────────────────
    void loadSettings() {
        loadedKey_ = g_db->getSetting("authKey", "");
        portSpin->setValue(toInt(g_db->getSetting("port", "8787"), 8787));
        keyEdit->setText(QString::fromStdString(loadedKey_));
        settingsLoaded_ = true;
    }

    void saveSettings() {
        if (!settingsLoaded_) return;   // ignore signals fired during construction
        g_db->setSetting("port", std::to_string(portSpin->value()));
        loadedKey_ = keyEdit->text().toStdString();
        g_db->setSetting("authKey", loadedKey_);
        if (g_gw) {
            Settings s = g_gw->settings();
            s.port = portSpin->value();
            s.authKey = loadedKey_;
            g_gw->updateSettings(s);
        }
    }

    // ── service start/stop ──────────────────────────────────────────────
    void toggleService() {
        if (g_gw && g_gw->running()) {
            g_gw->stop();
            setRunningUi(false, QString());
            refresh();
            return;
        }
        startBtn->setEnabled(false);
        QApplication::processEvents();

        saveSettings();
        g_gw = std::make_unique<Gateway>(g_db);
        Settings s;
        s.port = portSpin->value();
        s.authKey = loadedKey_;
        s.retriesPerNode = toInt(g_db->getSetting("retriesPerNode", "2"), 2);
        s.cooldownMs = toInt(g_db->getSetting("cooldownMs", "300000"), 300000);
        g_gw->updateSettings(s);
        bool ok = g_gw->start();
        startBtn->setEnabled(true);
        if (!ok) {
            std::string e = g_gw->lastError();
            g_gw.reset();
            setRunningUi(false, QString::fromStdString(e.empty() ? "failed to start" : e));
            QMessageBox::critical(this, QStringLiteral("\u542F\u52A8\u5931\u8D25"),
                QStringLiteral("\u65E0\u6CD5\u7ED1\u5B9A %1 \u7AEF\u53E3\u3002\n%2")
                    .arg(portSpin->value()).arg(QString::fromStdString(e)));
        } else {
            setRunningUi(true, QString());
        }
        refresh();
    }

    void setRunningUi(bool running, const QString& err) {
        running_ = running;
        if (running) {
            startBtn->setText(QStringLiteral("\u25A0 \u505C\u6B62\u670D\u52A1"));
            statusDot->setStyleSheet("background:#2ecc71; border-radius:6px;");
            statusLabel->setText(QStringLiteral("\u8FD0\u884C\u4E2D  http://127.0.0.1:%1/v1").arg(portSpin->value()));
            portSpin->setEnabled(false);
            keyEdit->setEnabled(false);
        } else {
            startBtn->setText(QStringLiteral("\u25B6 \u542F\u52A8\u670D\u52A1"));
            statusDot->setStyleSheet("background:#e74c3c; border-radius:6px;");
            statusLabel->setText(err.isEmpty() ? QStringLiteral("\u5DF2\u505C\u6B62")
                                               : QStringLiteral("\u9519\u8BEF: %1").arg(err));
            portSpin->setEnabled(true);
            keyEdit->setEnabled(true);
        }
    }

    void addNode() {
        Node blank;
        NodeDialog dlg(blank, this);
        if (dlg.exec() == QDialog::Accepted && dlg.valid()) {
            Node r = dlg.result();
            g_db->upsertNode(r);
            saveMapping(dlg, r);
            if (g_gw) g_gw->reloadNodes();
            refresh();
        }
    }

    void editNode(int row) {
        if (row < 0) return;
        auto nodes = g_db->listNodes();
        if (row >= (int)nodes.size()) return;
        NodeDialog dlg(nodes[row], this);
        if (dlg.exec() == QDialog::Accepted && dlg.valid()) {
            Node r = dlg.result();
            g_db->upsertNode(r);
            saveMapping(dlg, r);
            if (g_gw) g_gw->reloadNodes();
            refresh();
        }
    }

    // Persist the node's model binding: public name -> upstream model + node.
    void saveMapping(NodeDialog& dlg, const Node& r) {
        std::string upstream = dlg.selectedModel();
        if (upstream.empty()) return;
        std::string pub = dlg.publicName();

        // If the user renamed the public name of an existing binding for this
        // node, drop the stale row so public_name stays unique.
        auto maps = g_db->listModelMaps();
        for (auto& m : maps) {
            if (m.nodeId == r.id && m.publicName != pub) g_db->removeModelMap(m.id);
        }

        ModelMapping mm = g_db->findModelMap(pub);
        if (mm.id > 0) {
            // Rebinding an existing public name to this node.
            mm.nodeId = r.id;
            mm.upstreamModel = upstream;
        } else {
            mm.publicName = pub;
            mm.nodeId = r.id;
            mm.upstreamModel = upstream;
        }
        g_db->upsertModelMap(mm);
    }

    void deleteNode() {
        int row = nodeTable->currentRow();
        if (row < 0) { QMessageBox::information(this, "", QStringLiteral("\u8BF7\u5148\u9009\u62E9\u4E00\u4E2A\u8282\u70B9")); return; }
        auto nodes = g_db->listNodes();
        if (row >= (int)nodes.size()) return;
        if (QMessageBox::question(this, "", QStringLiteral("\u786E\u5B9A\u5220\u9664 [%1]?\n\u5176\u6A21\u578B\u6620\u5C04\u4E5F\u5C06\u4E00\u5E76\u5220\u9664\u3002").arg(QString::fromStdString(nodes[row].name))) == QMessageBox::Yes) {
            int id = nodes[row].id;
            g_db->removeNode(id);
            auto maps = g_db->listModelMaps();
            for (auto& m : maps) if (m.nodeId == id) g_db->removeModelMap(m.id);
            if (g_gw) g_gw->reloadNodes();
            refresh();
        }
    }

    void toggleEnabled(int row) {
        auto nodes = g_db->listNodes();
        if (row < 0 || row >= (int)nodes.size()) return;
        Node n = nodes[row];
        n.enabled = !n.enabled;
        g_db->upsertNode(n);
        if (g_gw) g_gw->reloadNodes();
        refresh();
    }

    // Sets one cell's text/alignment/colour, reusing the existing item when the
    // text is unchanged so Qt does not invalidate the whole row.
    static void setCell(QTableWidget* t, int row, int col, const QString& text,
                        Qt::Alignment align, const QColor* fg = nullptr,
                        const QString& tip = QString()) {
        QTableWidgetItem* item = t->item(row, col);
        if (!item) {
            item = new QTableWidgetItem;
            item->setTextAlignment(align);
            t->setItem(row, col, item);
        }
        if (item->text() != text) item->setText(text);
        if (fg) item->setForeground(QBrush(*fg));
        if (item->toolTip() != tip) item->setToolTip(tip);
    }

    void refresh() {
        auto nodes = g_db->listNodes();
        auto maps = g_db->listModelMaps();
        std::map<int, std::string> statuses;
        if (g_gw) statuses = g_gw->nodeStatus();

        std::map<int, NodeStat> perNode;
        for (auto& s : g_db->nodeStats()) perNode[s.nodeId] = s;

        // ── node table ────────────────────────────────────────────────────
        if (nodeTable->rowCount() != (int)nodes.size()) {
            nodeTable->setRowCount((int)nodes.size());
            nodeRowSig_.assign(nodes.size(), QString());
        }
        nodeTable->blockSignals(true);
        for (int i = 0; i < (int)nodes.size(); i++) {
            const auto& n = nodes[i];
            bool isAnthropic = (n.protocol == "anthropic");

            QStringList models;
            for (auto& m : maps) {
                if (m.nodeId != n.id) continue;
                models << (m.publicName == m.upstreamModel
                               ? QString::fromStdString(m.publicName)
                               : QStringLiteral("%1 \u2192 %2").arg(QString::fromStdString(m.publicName),
                                                                   QString::fromStdString(m.upstreamModel)));
            }

            QString tokText = QStringLiteral("0 / 0"), lastText = QStringLiteral("\u2014"), tokTip;
            auto nsIt = perNode.find(n.id);
            if (nsIt != perNode.end()) {
                const NodeStat& s = nsIt->second;
                tokText = QStringLiteral("%1 / %2").arg(fmtCount(s.promptTokens), fmtCount(s.completionTokens));
                lastText = s.lastUsedMs > 0 ? fmtFullTime(s.lastUsedMs) : QStringLiteral("\u2014");
                tokTip = QStringLiteral("\u7D2F\u8BA1 %1 \u6B21\u8BF7\u6C42").arg(s.requests);
            }
            QString statusTip = statuses.count(n.id) ? QString::fromStdString(statuses[n.id]) : QString();

            // Everything that affects the rendered row.
            QString sig = QStringLiteral("%1|%2|%3|%4|%5|%6|%7|%8")
                              .arg(n.id).arg(i)
                              .arg(QString::fromStdString(n.name))
                              .arg(isAnthropic ? 1 : 0)
                              .arg(QString::fromStdString(n.baseUrl))
                              .arg(models.join(QLatin1Char(',')))
                              .arg(tokText + lastText + statusTip)
                              .arg(n.enabled ? 1 : 0);
            if (i < (int)nodeRowSig_.size() && nodeRowSig_[i] == sig) continue;
            nodeRowSig_[i] = sig;

            QColor protoColor(isAnthropic ? "#d98d3a" : "#5aa9e6");
            QString protoTip = isAnthropic
                ? QStringLiteral("\u8BF7\u6C42 %1/v1/messages\uFF0C\u9274\u6743 x-api-key")
                      .arg(QString::fromStdString(n.baseUrl))
                : QStringLiteral("\u8BF7\u6C42 %1/chat/completions \u6216 /responses")
                      .arg(QString::fromStdString(n.baseUrl));

            setCell(nodeTable, i, 0, QString::number(i + 1), Qt::AlignCenter);
            setCell(nodeTable, i, 1, QString::fromStdString(n.name), Qt::AlignLeft,
                    nullptr, QStringLiteral("priority=%1").arg(n.priority));
            setCell(nodeTable, i, 2, isAnthropic ? QStringLiteral("Anthropic") : QStringLiteral("OpenAI"),
                    Qt::AlignCenter, &protoColor, protoTip);
            setCell(nodeTable, i, 3, QString::fromStdString(n.baseUrl), Qt::AlignLeft);
            setCell(nodeTable, i, 4, models.join(QStringLiteral(", ")), Qt::AlignLeft);
            setCell(nodeTable, i, 5, tokText, Qt::AlignCenter, nullptr, tokTip);
            setCell(nodeTable, i, 6, lastText, Qt::AlignCenter);

            // Reuse the checkbox widget instead of creating a new QCheckBox on
            // every refresh (creating/destroying widgets each second forced
            // constant relayout, which made dragging stutter).
            auto* cb = qobject_cast<QCheckBox*>(nodeTable->cellWidget(i, 7));
            if (!cb) {
                cb = new QCheckBox;
                nodeTable->setCellWidget(i, 7, cb);
                // The initial state is applied below with signals blocked, so
                // connecting here cannot fire a spurious toggle.
                connect(cb, &QCheckBox::toggled, this, [this, i]() { toggleEnabled(i); });
            }
            {
                QSignalBlocker block(cb);
                cb->setText(n.enabled ? QStringLiteral("\u542F\u7528") : QStringLiteral("\u7981\u7528"));
                cb->setChecked(n.enabled);
                cb->setToolTip(statusTip);
            }
        }
        nodeTable->blockSignals(false);

        // ── log table ─────────────────────────────────────────────────────
        // Metadata only. Full bodies are fetched in showLogDetail() so the poll
        // does not move hundreds of KB per row.
        cachedLogs = g_db->recentLogMeta(200);

        std::map<int64_t, Gateway::LiveStream> live;
        if (g_gw) for (auto& ls : g_gw->activeStreams()) live[ls.rowId] = ls;

        bool logLayoutChanged = (logTable->rowCount() != (int)cachedLogs.size())
                                || (logRowIds_.size() != cachedLogs.size());
        if (!logLayoutChanged) {
            // Same count: rows may still have shifted (a new request at the top).
            for (size_t i = 0; i < cachedLogs.size(); ++i)
                if (logRowIds_[i] != cachedLogs[i].id) { logLayoutChanged = true; break; }
        }
        if (logLayoutChanged) {
            logTable->setRowCount((int)cachedLogs.size());
            logRowIds_.resize(cachedLogs.size());
            logRowSig_.assign(cachedLogs.size(), QString());
            for (size_t i = 0; i < cachedLogs.size(); ++i) logRowIds_[i] = cachedLogs[i].id;
        }

        static const QColor cInFlight("#f1c40f");
        static const QColor cFail("#e74c3c");

        for (int i = 0; i < (int)cachedLogs.size(); i++) {
            const auto& l = cachedLogs[i];
            auto liveIt = live.find(l.id);
            bool inFlight = !l.finished || liveIt != live.end();
            bool ok = (l.status >= 200 && l.status < 300);

            QString tokText, summary;
            if (inFlight && liveIt != live.end()) {
                double secs = (NowMs() - liveIt->second.startedMs) / 1000.0;
                tokText = QStringLiteral("~%1 \u5B57 / %2s")
                              .arg(fmtCount(liveIt->second.textChars)).arg(secs, 0, 'f', 1);
                summary = QStringLiteral("\u63A5\u6536\u4E2D\u2026  %1").arg(fmtCount(liveIt->second.bytes));
            } else if (inFlight) {
                tokText = QStringLiteral("-");
                summary = QStringLiteral("\u63A5\u6536\u4E2D\u2026");
            } else {
                tokText = (l.promptTokens || l.completionTokens)
                              ? QStringLiteral("%1 / %2").arg(fmtCount(l.promptTokens),
                                                             fmtCount(l.completionTokens))
                              : QStringLiteral("-");
                if (!l.error.empty()) {
                    summary = QString::fromStdString(l.error);
                } else {
                    summary = l.stream ? QStringLiteral("stream") : QStringLiteral("json");
                    if (l.reqBodyLen > 0)
                        summary += QStringLiteral("  \u00B7 %1B  \u00B7 \u53CC\u51FB\u770B\u8BE6\u60C5")
                                       .arg(fmtCount(l.reqBodyLen));
                }
            }

            QString stText = inFlight ? QStringLiteral("\u8FDB\u884C\u4E2D")
                                      : (ok ? QStringLiteral("OK") : QString::number(l.status));

            // Skip rows whose rendered content is unchanged.
            QString sig = QString::fromStdString(l.model) + QLatin1Char('|') +
                          QString::fromStdString(l.upstreamModel) + QLatin1Char('|') +
                          QString::fromStdString(l.nodeName) + QLatin1Char('|') +
                          stText + QLatin1Char('|') + tokText + QLatin1Char('|') + summary;
            if (i < (int)logRowSig_.size() && logRowSig_[i] == sig) continue;
            logRowSig_[i] = sig;

            setCell(logTable, i, 0, fmtTime(l.ts / 1000), Qt::AlignLeft);
            setCell(logTable, i, 1, QString::fromStdString(l.model), Qt::AlignLeft);
            setCell(logTable, i, 2, QString::fromStdString(l.upstreamModel), Qt::AlignLeft);
            setCell(logTable, i, 3, QString::fromStdString(l.nodeName), Qt::AlignLeft);

            const QColor* stColor = inFlight ? &cInFlight : (ok ? nullptr : &cFail);
            setCell(logTable, i, 4, stText, Qt::AlignCenter, stColor);
            setCell(logTable, i, 5, tokText, Qt::AlignCenter);
            setCell(logTable, i, 6, summary, Qt::AlignLeft);
        }
    }

    // Full detail viewer for one log row: exactly what was forwarded upstream
    // and what the upstream sent back.
    void showLogDetail(int row) {
        if (row < 0 || row >= (int)cachedLogs.size()) return;
        // Fetch the full row (with bodies) on demand — the table only holds
        // metadata so the periodic refresh stays cheap.
        RequestLog l = g_db->requestById(cachedLogs[row].id);
        if (l.id <= 0) l = cachedLogs[row];

        QDialog dlg(this);
        dlg.setWindowTitle(QStringLiteral("\u8BF7\u6C42\u8BE6\u60C5"));
        dlg.resize(1000, 760);
        // Resizable: the user asked for a freely resizable popup.
        dlg.setSizeGripEnabled(true);
        dlg.setMinimumSize(520, 360);
        QFont mono(QStringLiteral("Consolas"), 10);
        auto* lay = new QVBoxLayout(&dlg);
        lay->setContentsMargins(14, 12, 14, 12);
        lay->setSpacing(8);

        auto* head = new QLabel(QStringLiteral(
            "<b>%1</b> &nbsp; \u8282\u70B9: <b>%2</b> &nbsp; \u72B6\u6001: <b>%3</b> &nbsp; "
            "\u6D41\u5F0F: %4 &nbsp; Tokens: %5 / %6<br>"
            "\u5BA2\u6237\u7AEF\u6A21\u578B: <code>%7</code> &nbsp;\u2192&nbsp; "
            "\u5B9E\u9645\u8F6C\u53D1\u6A21\u578B: <code>%8</code>")
            .arg(fmtFullTime(l.ts))
            .arg(QString::fromStdString(l.nodeName).toHtmlEscaped())
            .arg(l.status)
            .arg(l.stream ? QStringLiteral("\u662F") : QStringLiteral("\u5426"))
            .arg(fmtCount(l.promptTokens), fmtCount(l.completionTokens))
            .arg(QString::fromStdString(l.model).toHtmlEscaped())
            .arg(QString::fromStdString(l.upstreamModel).toHtmlEscaped()));
        head->setTextFormat(Qt::RichText);
        head->setWordWrap(true);
        lay->addWidget(head);

        // Body container: one widget per view, swapped by the buttons below.
        auto* bodyStack = new QStackedWidget;
        lay->addWidget(bodyStack, 1);

        // ── JSON tree views (collapsible) ───────────────────────────────
        // Palette for the tree. The global stylesheet only themes QTableWidget,
        // so a QTreeWidget with alternating rows would otherwise use the default
        // LIGHT alternate base while inheriting light text — unreadable.
        const QColor cKey   ("#9cdcfe");   // field names
        const QColor cStr   ("#ce9178");   // strings
        const QColor cNum   ("#b5cea8");   // numbers
        const QColor cBool  ("#569cd6");   // true/false/null
        const QColor cMeta  ("#7f848e");   // "{ 5 }" / "[ 3 ]" summaries

        auto makeJsonTree = [&](const std::string& text, const QString& title) {
            auto* box = new QWidget;
            auto* bl = new QVBoxLayout(box);
            bl->setContentsMargins(0, 0, 0, 0);
            bl->setSpacing(4);
            bl->addWidget(new QLabel(QStringLiteral("<b>%1</b>").arg(title)));
            auto* tree = new QTreeWidget;
            tree->setColumnCount(2);
            tree->setHeaderLabels({QStringLiteral("\u5B57\u6BB5"), QStringLiteral("\u503C")});
            tree->setFont(mono);
            tree->setAlternatingRowColors(true);
            tree->setUniformRowHeights(true);
            tree->setRootIsDecorated(true);
            tree->setExpandsOnDoubleClick(true);
            tree->setStyleSheet(QStringLiteral(
                "QTreeWidget { background:#1e1f22; alternate-background-color:#26272b;"
                "  color:#e6e6e6; border:1px solid #3a3b40; }"
                "QTreeWidget::item { padding:2px 4px; }"
                "QTreeWidget::item:selected { background:#094771; color:#ffffff; }"
                "QHeaderView::section { background:#2d2e33; color:#cccccc;"
                "  padding:4px 6px; border:none; border-right:1px solid #3a3b40; }"));
            // Field column fixed-ish, value column takes the rest.
            tree->header()->setSectionResizeMode(0, QHeaderView::Interactive);
            tree->header()->setSectionResizeMode(1, QHeaderView::Stretch);
            tree->header()->setStretchLastSection(true);
            tree->setColumnWidth(0, 280);
            bl->addWidget(tree, 1);

            // Long strings are truncated for display; the tooltip keeps the full
            // text so a paragraph does not blow up the tree width.
            const int kMaxValChars = 240;
            auto setVal = [&](QTreeWidgetItem* item, const QString& shown,
                              const QColor& color, const QString& tip) {
                item->setText(1, shown);
                item->setForeground(1, QBrush(color));
                if (!tip.isEmpty()) item->setToolTip(1, tip);
            };
            auto elide = [&](const QString& s, int maxChars) {
                if (s.size() <= maxChars) return s;
                return s.left(maxChars) + QStringLiteral(" \u2026 (\u5171 %1 \u5B57)").arg(s.size());
            };

            QJsonParseError pe{};
            QJsonDocument doc = QJsonDocument::fromJson(
                QByteArray::fromStdString(text), &pe);
            if (!text.empty() && pe.error == QJsonParseError::NoError) {
                // Cap the number of rendered nodes: a long stream can contain
                // thousands of events and the tree would become unusable.
                const int kMaxNodes = 4000;
                int nodes = 0;
                bool truncated = false;

                // std::function so the lambda can recurse into itself.
                // NOTE: QJsonObject/QJsonArray accessors return by value, so the
                // result must be bound to a named local before iterating — using
                // a temporary gives iterators into a destroyed object (crash).
                std::function<void(QTreeWidgetItem*, const QString&, const QJsonValue&)> fill =
                    [&](QTreeWidgetItem* parent, const QString& key, const QJsonValue& v) {
                    if (nodes >= kMaxNodes) { truncated = true; return; }
                    nodes++;
                    auto* item = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(tree);
                    item->setText(0, key);
                    item->setForeground(0, QBrush(cKey));
                    if (v.isObject()) {
                        const QJsonObject obj = v.toObject();
                        setVal(item, QStringLiteral("{ %1 }").arg(obj.size()), cMeta,
                               QStringLiteral("%1 \u4E2A\u5B57\u6BB5").arg(obj.size()));
                        for (auto it = obj.begin(); it != obj.end(); ++it)
                            fill(item, it.key(), it.value());
                    } else if (v.isArray()) {
                        const QJsonArray arr = v.toArray();
                        setVal(item, QStringLiteral("[ %1 ]").arg(arr.size()), cMeta,
                               QStringLiteral("%1 \u4E2A\u5143\u7D20").arg(arr.size()));
                        int idx = 0;
                        for (const auto& e : arr)
                            fill(item, QStringLiteral("[%1]").arg(idx++), e);
                    } else if (v.isString()) {
                        const QString s = v.toString();
                        setVal(item, elide(s, kMaxValChars), cStr, s);
                    } else if (v.isBool()) {
                        setVal(item, v.toBool() ? QStringLiteral("true") : QStringLiteral("false"),
                               cBool, QString());
                    } else if (v.isNull()) {
                        setVal(item, QStringLiteral("null"), cBool, QString());
                    } else {
                        setVal(item, QString::number(v.toDouble()), cNum, QString());
                    }
                };
                if (doc.isObject()) {
                    const QJsonObject rootObj = doc.object();
                    for (auto it = rootObj.begin(); it != rootObj.end(); ++it)
                        fill(nullptr, it.key(), it.value());
                } else if (doc.isArray()) {
                    const QJsonArray rootArr = doc.array();
                    int idx = 0;
                    for (const auto& e : rootArr) fill(nullptr, QStringLiteral("[%1]").arg(idx++), e);
                }
                tree->collapseAll();
                // Auto-expand down the first container chain so there is real
                // nested content on screen immediately (the first top-level key
                // is often a scalar such as max_tokens).
                QTreeWidgetItem* cur = nullptr;
                for (int i = 0; i < tree->topLevelItemCount(); ++i) {
                    if (tree->topLevelItem(i)->childCount() > 0) {
                        cur = tree->topLevelItem(i);
                        break;
                    }
                }
                for (int depth = 0; cur && depth < 3; ++depth) {
                    cur->setExpanded(true);
                    QTreeWidgetItem* next = nullptr;
                    for (int i = 0; i < cur->childCount(); ++i) {
                        if (cur->child(i)->childCount() > 0) { next = cur->child(i); break; }
                    }
                    cur = next;
                }
                if (truncated) {
                    auto* t = new QTreeWidgetItem(tree);
                    t->setText(0, QStringLiteral("\u2026"));
                    setVal(t, QStringLiteral("\u5185\u5BB9\u8FC7\u957F\uFF0C\u4EC5\u663E\u793A\u524D %1 \u4E2A\u8282\u70B9")
                                  .arg(kMaxNodes), cMeta, QString());
                }
            } else {
                auto* item = new QTreeWidgetItem(tree);
                item->setText(0, QStringLiteral("(\u65E0\u6CD5\u89E3\u6790\u4E3A JSON)"));
                item->setForeground(0, QBrush(cMeta));
                QString raw = QString::fromStdString(text);
                setVal(item, elide(raw, kMaxValChars), cStr, raw);
            }
            return box;
        };

        // ── Raw text views (what the client actually sees) ──────────────
        auto makeRawView = [&](const std::string& text, const QString& title) {
            auto* box = new QWidget;
            auto* bl = new QVBoxLayout(box);
            bl->setContentsMargins(0, 0, 0, 0);
            bl->setSpacing(4);
            bl->addWidget(new QLabel(QStringLiteral("<b>%1</b>").arg(title)));
            auto* te = new QPlainTextEdit;
            te->setReadOnly(true);
            te->setLineWrapMode(QPlainTextEdit::WidgetWidth);
            te->setFont(mono);
            te->setPlainText(text.empty() ? QStringLiteral("(\u7A7A)") : QString::fromStdString(text));
            bl->addWidget(te, 1);
            return box;
        };

        // For streaming responses the stored body is raw SSE; for the "正文"
        // view we collapse it into the plain text the client renders.
        auto sseToPlain = [](const std::string& sse) -> std::string {
            std::string out;
            size_t pos = 0;
            while (pos < sse.size()) {
                size_t nl = sse.find('\n', pos);
                std::string line = sse.substr(pos, (nl == std::string::npos ? sse.size() : nl) - pos);
                pos = (nl == std::string::npos) ? sse.size() : nl + 1;
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.rfind("data:", 0) != 0) continue;
                std::string d = line.substr(5);
                while (!d.empty() && (d.front() == ' ' || d.front() == '\t')) d.erase(0, 1);
                if (d.empty() || d == "[DONE]") continue;
                try {
                    auto j = nlohmann::json::parse(d);
                    if (j.contains("choices") && j["choices"].is_array() && !j["choices"].empty()) {
                        const auto& dl = j["choices"][0].value("delta", nlohmann::json::object());
                        if (dl.contains("reasoning_content") && dl["reasoning_content"].is_string())
                            out += dl["reasoning_content"].get<std::string>();
                        if (dl.contains("content") && dl["content"].is_string())
                            out += dl["content"].get<std::string>();
                    }
                    if (j.contains("delta") && j["delta"].is_object()) {
                        const auto& dd = j["delta"];
                        if (dd.contains("text") && dd["text"].is_string())
                            out += dd["text"].get<std::string>();
                    }
                    if (j.contains("delta") && j["delta"].is_string())
                        out += j["delta"].get<std::string>();
                } catch (...) {}
            }
            return out;
        };

        // Collect the SSE `data:` payloads into a JSON array so a streamed
        // response can still be browsed in the JSON tree view.
        auto sseToJsonArray = [](const std::string& sse) -> std::string {
            nlohmann::json arr = nlohmann::json::array();
            size_t pos = 0;
            while (pos < sse.size()) {
                size_t nl = sse.find('\n', pos);
                std::string line = sse.substr(pos, (nl == std::string::npos ? sse.size() : nl) - pos);
                pos = (nl == std::string::npos) ? sse.size() : nl + 1;
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.rfind("data:", 0) != 0) continue;
                std::string d = line.substr(5);
                while (!d.empty() && (d.front() == ' ' || d.front() == '\t')) d.erase(0, 1);
                if (d.empty() || d == "[DONE]") continue;
                try {
                    arr.push_back(nlohmann::json::parse(d));
                } catch (...) {
                    arr.push_back(d);   // keep unparseable payloads visible
                }
            }
            if (arr.empty()) {
                // Nothing parseable (e.g. an error body): fall back to raw text.
                return "{\"_raw\": " + nlohmann::json(sse).dump() + "}";
            }
            return arr.dump();
        };

        std::string reqRaw = l.reqBody;
        std::string respRaw = l.respBody;
        std::string respPlain = l.stream ? sseToPlain(l.respBody) : l.respBody;
        // For streams, the response body is raw SSE, which is not a single JSON
        // document. Present the parsed events as an array instead so the JSON
        // viewer stays useful (each event is expandable).
        std::string respJsonSrc = l.stream ? sseToJsonArray(l.respBody) : l.respBody;

        bodyStack->addWidget(makeJsonTree(reqRaw, QStringLiteral("\u8BF7\u6C42\u4F53 JSON \u89E3\u6790")));
        bodyStack->addWidget(makeJsonTree(respJsonSrc, QStringLiteral("\u54CD\u5E94\u4F53 JSON \u89E3\u6790")));
        bodyStack->addWidget(makeRawView(reqRaw, QStringLiteral("\u8BF7\u6C42\u4F53\u6B63\u6587")));
        bodyStack->addWidget(makeRawView(
            l.stream ? (QStringLiteral("[\u6D41\u5F0F\u54CD\u5E94\u6B63\u6587]\n") + QString::fromStdString(respPlain)).toStdString()
                     : respRaw,
            QStringLiteral("\u54CD\u5E94\u4F53\u6B63\u6587")));

        // ── View switcher ───────────────────────────────────────────────
        auto* viewRow = new QHBoxLayout;
        auto* bReqJson = new QPushButton(QStringLiteral("\u8BF7\u6C42\u4F53 JSON \u89E3\u6790"));
        auto* bRespJson = new QPushButton(QStringLiteral("\u54CD\u5E94\u4F53 JSON \u89E3\u6790"));
        auto* bReqRaw = new QPushButton(QStringLiteral("\u8BF7\u6C42\u4F53\u6B63\u6587"));
        auto* bRespRaw = new QPushButton(QStringLiteral("\u54CD\u5E94\u4F53\u6B63\u6587"));
        for (auto* b : {bReqJson, bRespJson, bReqRaw, bRespRaw}) {
            b->setCheckable(true);
            viewRow->addWidget(b);
        }
        viewRow->addStretch();
        auto* close = new QPushButton(QStringLiteral("\u5173\u95ED"));
        close->setDefault(true);
        viewRow->addWidget(close);
        lay->addLayout(viewRow);

        auto select = [&](int idx) {
            bodyStack->setCurrentIndex(idx);
            bReqJson->setChecked(idx == 0);
            bRespJson->setChecked(idx == 1);
            bReqRaw->setChecked(idx == 2);
            bRespRaw->setChecked(idx == 3);
        };
        connect(bReqJson, &QPushButton::clicked, &dlg, [select]() { select(0); });
        connect(bRespJson, &QPushButton::clicked, &dlg, [select]() { select(1); });
        connect(bReqRaw, &QPushButton::clicked, &dlg, [select]() { select(2); });
        connect(bRespRaw, &QPushButton::clicked, &dlg, [select]() { select(3); });
        connect(close, &QPushButton::clicked, &dlg, [&dlg]() { dlg.accept(); });
        select(0);

        dlg.exec();
    }
};

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);
    // Embedded via resources/icon.qrc (CMAKE_AUTORCC); applies to the main
    // window, its dialogs and the taskbar. The .exe file icon comes from
    // resources/app.rc (compiled by rc.exe).
    app.setWindowIcon(QIcon(":/app_icon.png"));

    // Single-instance lock: two processes racing for the same port and the same
    // WAL database produced confusing half-dead states (the old crash mystery).
    // A named mutex held for the process lifetime makes the second launch pop a
    // message and exit.
    HANDLE singleInstance = CreateMutexA(nullptr, TRUE, "Local\\MultiNodeGatewaySingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        QMessageBox::information(nullptr, "MultiNode Gateway",
            QStringLiteral("\u5DF2\u6709\u4E00\u4E2A MultiNode Gateway \u5728\u8FD0\u884C\uFF0C"
                           "\u8BF7\u770B\u4EFB\u52A1\u680F\u56FE\u6807\u3002"));
        return 0;
    }
    // Rotating file log next to gateway.db: the exe has no console and WER is
    // disabled on this machine, so silent exits used to leave no trace at all.
    glogInit(DbDir());
    QFont f = app.font(); f.setPointSize(10); app.setFont(f);
    app.setStyleSheet(R"(
        * { font-size: 13px; }
        QWidget { background-color: #1a1b1e; color: #e0e0e0; }
        QTableWidget { background-color: #25262b; alternate-background-color: #2a2b30; gridline-color: #3a3b40; }
        QTableWidget::item:selected { background-color: #3498db; color: white; }
        QHeaderView::section { background-color: #2d2e33; color: #ccc; padding: 4px; border: none; }
        QPushButton { padding: 6px 14px; border-radius: 4px; border: 1px solid #444; background: #2d2e33; }
        QPushButton:hover { background: #3a3b40; }
        QPushButton:pressed { background: #444; }
        QLineEdit, QSpinBox, QComboBox { background-color: #2d2e33; border: 1px solid #444; border-radius: 3px; padding: 4px; }
        QComboBox::drop-down { border: none; width: 24px; }
        QComboBox QAbstractItemView { background-color: #2d2e33; color: #e0e0e0; }
        QCheckBox { spacing: 6px; }
        QGroupBox { border: 1px solid #3a3b40; border-radius: 6px; margin-top: 8px; padding-top: 12px; }
        QGroupBox::title { subcontrol-position: top left; left: 10px; }
    )");

    std::string dbPath = DbDir() + "/gateway.db";
    g_db = std::make_shared<Db>(dbPath);
    glog("db opened: " + dbPath);

    MainWindow w(nullptr);
    w.show();
    int rc = app.exec();
    if (g_gw) g_gw->stop();
    g_gw.reset();
    glog("exit");
    return rc;
}






