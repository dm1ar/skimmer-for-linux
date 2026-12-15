/* Qt Widgets front end for the Skimmer C engine. GPL-3.0-or-later. */
#include "qt_waterfall.h"

#include "callsign.h"
#include "cw_words.h"
#include "decode_deepcw.h"
#include "freq_table.h"
#include "pipeline.h"
#include "scp_update.h"
#include "tci_client.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDate>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QHeaderView>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QLocale>
#include <QMainWindow>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QSpinBox>
#include <QSplitter>
#include <QStatusBar>
#include <QSyntaxHighlighter>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QToolBar>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace {
constexpr auto applicationId = "cz.ok1br.skimmer_for_linux_qt6";
constexpr double routeHz = 25.0;
constexpr double freeRouteHz = 60.0;
constexpr gsize historyLimit = 20000;
constexpr int spectrumBacklog = 48;
const QRegularExpression callToken(QStringLiteral("[A-Z0-9/]+"));

QString configDir()
{
    return QString::fromUtf8(g_get_user_config_dir()) + "/skimmer-for-linux-qt6";
}

void seedQtProfile()
{
    const auto source = QString::fromUtf8(g_get_user_config_dir()) + "/skimmer-for-linux/";
    if (!QDir().mkpath(configDir()))
        return;
    for (const auto *name : {"settings.ini", "master.scp", "master.scp.state"}) {
        const auto destination = configDir() + '/' + name;
        if (!QFile::exists(destination) && QFile::exists(source + name) &&
            !QFile::copy(source + name, destination))
            qWarning("Could not copy %s into the Qt profile", name);
    }
}

class Settings {
public:
    Settings() : keys_(g_key_file_new(), g_key_file_free)
    {
        g_key_file_load_from_file(keys_.get(), QFile::encodeName(configDir() + "/settings.ini"),
                                  G_KEY_FILE_KEEP_COMMENTS, nullptr);
        if (!g_key_file_has_key(keys_.get(), "tci", "server", nullptr)) {
            const QString host = string("tci", "host").trimmed();
            const int port = integer("tci", "port", SKIM_TCI_DEFAULT_PORT);
            if (!host.isEmpty() && (host != "127.0.0.1" || port != SKIM_TCI_DEFAULT_PORT))
                set("tci", "server", QStringLiteral("ws://%1:%2").arg(host).arg(
                        port > 0 && port <= 65535 ? port : SKIM_TCI_DEFAULT_PORT));
        }
    }

    QString string(const char *group, const char *key, const QString &fallback = {}) const
    {
        std::unique_ptr<char, decltype(&g_free)> value(
            g_key_file_get_string(keys_.get(), group, key, nullptr), g_free);
        return value ? QString::fromUtf8(value.get()) : fallback;
    }

    int integer(const char *group, const char *key, int fallback) const
    {
        bool ok = false;
        const int value = string(group, key).toInt(&ok);
        return ok ? value : fallback;
    }

    bool flag(const char *group, const char *key, bool fallback) const
    {
        return string(group, key, fallback ? "true" : "false") == "true";
    }

    void set(const char *group, const char *key, const QString &value)
    {
        g_key_file_set_string(keys_.get(), group, key, value.toUtf8().constData());
    }

    void set(const char *group, const char *key, int value)
    {
        g_key_file_set_integer(keys_.get(), group, key, value);
    }

    void setFlag(const char *group, const char *key, bool value)
    {
        g_key_file_set_boolean(keys_.get(), group, key, value);
    }

    bool save() const
    {
        const auto path = QFile::encodeName(configDir() + "/settings.ini");
        if (skim_tci_receiver_override() >= 0) {
            std::unique_ptr<GKeyFile, decltype(&g_key_file_free)> saved(g_key_file_new(), g_key_file_free);
            if (g_key_file_load_from_file(saved.get(), path.constData(), G_KEY_FILE_NONE, nullptr)) {
                if (g_key_file_has_key(saved.get(), "tci", "receiver", nullptr))
                    g_key_file_set_integer(keys_.get(), "tci", "receiver",
                                           g_key_file_get_integer(saved.get(), "tci", "receiver", nullptr));
                else
                    g_key_file_remove_key(keys_.get(), "tci", "receiver", nullptr);
            }
        }
        return QDir().mkpath(configDir()) && g_key_file_save_to_file(keys_.get(), path.constData(), nullptr);
    }

private:
    std::unique_ptr<GKeyFile, decltype(&g_key_file_free)> keys_;
};

class DecodeText final : public QPlainTextEdit {
public:
    using QPlainTextEdit::QPlainTextEdit;
    std::function<void(const QString &)> callClicked;

protected:
    void mouseReleaseEvent(QMouseEvent *event) override
    {
        QPlainTextEdit::mouseReleaseEvent(event);
        if (event->button() != Qt::LeftButton || textCursor().hasSelection() || !callClicked)
            return;
        const auto cursor = cursorForPosition(event->position().toPoint());
        const auto line = cursor.block();
        const int position = cursor.position() - line.position();
        auto matches = callToken.globalMatch(line.text());
        while (matches.hasNext()) {
            const auto match = matches.next();
            if (position >= match.capturedStart() && position < match.capturedEnd()) {
                callClicked(match.captured());
                return;
            }
        }
    }
};

class DecodeHighlight final : public QSyntaxHighlighter {
public:
    using QSyntaxHighlighter::QSyntaxHighlighter;
    bool keywords = true;
    int draft = 0;
    std::function<bool(const QByteArray &)> worked;

protected:
    void highlightBlock(const QString &text) override
    {
        static const std::array<QColor, SKIM_CW_WORD_N_ROLES> colors{
            QColor{}, QColor("#bb8722"), QColor("#428ed0"), QColor("#a77dd6"), QColor("#d17464")
        };
        auto matches = callToken.globalMatch(text);
        while (matches.hasNext()) {
            const auto match = matches.next();
            if (match.capturedEnd() == text.size() && currentBlock() == document()->lastBlock())
                continue;
            const auto token = match.captured().toLatin1();
            QTextCharFormat format;
            if (skim_callsign_dict_has(token.constData())) {
                format.setForeground(worked && worked(token) ? QColor("#888888") : QColor("#42ad72"));
                format.setFontUnderline(true);
            } else if (const auto role = skim_cw_word_role(token.constData());
                       keywords && role != SKIM_CW_WORD_NONE) {
                format.setForeground(colors.at(role));
            }
            setFormat(match.capturedStart(), match.capturedLength(), format);
        }
        const int draftStart = document()->characterCount() - 1 - draft - currentBlock().position();
        if (draft && draftStart < text.size())
            setFormat(std::max(0, draftStart), text.size() - std::max(0, draftStart), QColor("#888888"));
    }
};

struct Event {
    enum Kind { Station, Gone, Text, Over, Spectrum, Vfo, State, Started } kind;
    SkimStation station{};
    QByteArray data;
    double frequency = 0;
    double bin = 0;
    SkimPaneOpKind op = SKIM_PANE_OP_APPEND;
    guint erase = 0;
    guint final = 0;
    bool ok = false;

    explicit Event(Kind kind) : kind(kind) {}
};

struct BandDecodeRow {
    QWidget *widget;
    QLineEdit *text;
    QString shown;
};

class Window final : public QMainWindow {
public:
    Window();
    ~Window() override;

private:
    void configureDisplay();
    void configureServices();
    void preferences();
    void about();
    void persist();
    void start();
    void stop();
    void replay(std::stop_token token, const QString &path, double rate, double center);
    void post(Event event);
    void drain();
    void resolve();
    void refreshStations();
    QWidget *makeBandDecodePane();
    void syncBandDecodeRows();
    void refreshBandDecodes();
    void applyBandDecodeFont(QLineEdit *text) const;
    SkimFreqSlot *tunedHistory() const;
    void clearTunedText();
    void refreshText();
    void refreshStatus();
    void tune(const QString &call, double hz);

    Settings settings_;
    Waterfall *waterfall_;
    DecodeText *decoded_;
    DecodeHighlight *highlight_;
    QLabel *tunedTitle_;
    QLabel *stationEmpty_;
    QTableWidget *stationView_;
    QVBoxLayout *bandDecodeLayout_;
    QLabel *bandDecodeEmpty_;
    QSpinBox *bandDecodeFont_;
    std::map<QString, BandDecodeRow> bandDecodeRows_;
    QAction *waterfallAction_;
    QLabel *link_;
    QString scpStatus_;
    std::unique_ptr<SkimPipeline, decltype(&skim_pipeline_free)> pipeline_{nullptr, skim_pipeline_free};
    std::unique_ptr<SkimRbnFeed, decltype(&skim_rbn_feed_free)> rbn_{nullptr, skim_rbn_feed_free};
    std::unique_ptr<SkimScpUpdater, decltype(&skim_scp_updater_free)> scp_{nullptr, skim_scp_updater_free};
    std::unique_ptr<SkimFreqTable, decltype(&skim_freq_table_free)> histories_{skim_freq_table_new(1024), skim_freq_table_free};
    std::jthread worker_;
    std::mutex queueMutex_;
    std::deque<Event> queue_;
    int spectrumQueued_ = 0;
    std::map<QString, SkimStation> stations_;
    std::vector<std::pair<QString, double>> shownCalls_;
    QString tunedCall_;
    double vfo_ = 0;
    double tunedHz_ = 0;
    bool starting_ = false;
    bool ready_ = false;
    bool replaying_ = false;
    int receiver() const;
};

Window::Window()
{
    resize(1120, 660);
    auto *toolbar = addToolBar(tr("View"));
    toolbar->setMovable(false);
    waterfallAction_ = toolbar->addAction(tr("Waterfall"));
    waterfallAction_->setCheckable(true);
    waterfallAction_->setChecked(settings_.string("ui", "view", "waterfall") != "none");
    toolbar->addAction(tr("Preferences"), this, &Window::preferences);
    toolbar->addAction(tr("About"), this, &Window::about);
    link_ = new QLabel;
    link_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    statusBar()->addPermanentWidget(link_);

    auto *vertical = new QSplitter(Qt::Vertical);
    vertical->setChildrenCollapsible(false);
    waterfall_ = new Waterfall;
    vertical->addWidget(waterfall_);
    auto *horizontal = new QSplitter(Qt::Horizontal);
    horizontal->setChildrenCollapsible(false);
    auto makePane = [](QSplitter *parent, QWidget *heading, QWidget *body) {
        auto *pane = new QWidget;
        auto *layout = new QVBoxLayout(pane);
        layout->setContentsMargins(8, 8, 8, 8);
        layout->addWidget(heading);
        layout->addWidget(body, 1);
        parent->addWidget(pane);
        return layout;
    };

    tunedTitle_ = new QLabel(tr("Tuned decode"));
    decoded_ = new DecodeText;
    decoded_->setReadOnly(true);
    decoded_->setUndoRedoEnabled(false);
    decoded_->setAccessibleName(tr("Tuned CW text"));
    auto *heading = new QLabel(tr("Live CW callsigns"));
    for (auto *label : {tunedTitle_, heading}) {
        auto bold = label->font();
        bold.setBold(true);
        label->setFont(bold);
    }
    auto *tunedHeader = new QWidget;
    auto *tunedControls = new QHBoxLayout(tunedHeader);
    tunedControls->setContentsMargins(0, 0, 0, 0);
    auto *clear = new QPushButton(tr("Clear"));
    clear->setToolTip(tr("Clear the tuned decode text"));
    connect(clear, &QPushButton::clicked, this, &Window::clearTunedText);
    tunedControls->addWidget(clear);
    tunedControls->addWidget(tunedTitle_, 1);
    makePane(horizontal, tunedHeader, decoded_)->parentWidget()->setMinimumWidth(220);
    stationView_ = new QTableWidget(0, 2);
    stationView_->setAccessibleName(heading->text());
    stationView_->setHorizontalHeaderLabels({tr("Callsign"), tr("Frequency (kHz)")});
    stationView_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    stationView_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    stationView_->verticalHeader()->hide();
    stationView_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    stationView_->setSelectionBehavior(QAbstractItemView::SelectRows);
    stationView_->setAlternatingRowColors(true);
    stationEmpty_ = new QLabel(tr("No CW callsigns yet"));
    stationEmpty_->setAlignment(Qt::AlignCenter);
    auto *callsignPane = makePane(horizontal, heading, stationView_);
    callsignPane->addWidget(stationEmpty_);
    callsignPane->parentWidget()->setMinimumWidth(225);
    horizontal->addWidget(makeBandDecodePane());
    horizontal->setStretchFactor(0, 1);
    horizontal->setStretchFactor(2, 1);
    horizontal->setSizes({380, 240, 500});
    vertical->addWidget(horizontal);
    vertical->setSizes({410, 250});
    setCentralWidget(vertical);

    highlight_ = new DecodeHighlight(decoded_->document());
    highlight_->worked = [this](const QByteArray &call) {
        return ready_ && skim_dup_verdict_gray(skim_pipeline_dup_verdict(
                       pipeline_.get(), call.constData(), tunedHz_ > 0 ? tunedHz_ : vfo_));
    };
    decoded_->callClicked = [this](const QString &call) {
        const auto station = stations_.find(call);
        if (station != stations_.end())
            tune(call, station->second.freq_hz);
        else if (skim_callsign_dict_has(call.toLatin1().constData()))
            tune(call, tunedHz_ > 0 ? tunedHz_ : vfo_);
    };
    waterfall_->stationClicked = [this](const QString &call, double hz) { tune(call, hz); };

    connect(waterfallAction_, &QAction::toggled, this, [this](bool shown) {
        settings_.set("ui", "view", shown ? QStringLiteral("waterfall") : QStringLiteral("none"));
        waterfall_->setVisible(shown);
        if (ready_)
            skim_pipeline_set_spectrum_enabled(pipeline_.get(), shown);
        persist();
    });
    configureDisplay();
    configureServices();
    refreshStations();

    auto *ui = new QTimer(this);
    connect(ui, &QTimer::timeout, this, [this] {
        for (int i = 0; i < 8 && g_main_context_pending(nullptr); ++i)
            g_main_context_iteration(nullptr, FALSE);
        drain();
    });
    ui->start(30);
    auto *band = new QTimer(this);
    connect(band, &QTimer::timeout, this, &Window::refreshBandDecodes);
    band->start(250);
    auto *status = new QTimer(this);
    connect(status, &QTimer::timeout, this, &Window::refreshStatus);
    status->start(1000);
    auto *retry = new QTimer(this);
    connect(retry, &QTimer::timeout, this, &Window::start);
    retry->start(3000);
    QTimer::singleShot(0, this, &Window::start);
}

Window::~Window()
{
    stop();
    scp_.reset();
}

void Window::persist()
{
    if (!settings_.save())
        statusBar()->showMessage(tr("Could not save settings"), 5000);
}

int Window::receiver() const
{
    const int override = skim_tci_receiver_override();
    const int saved = settings_.integer("tci", "receiver", 0);
    return override >= 0 ? override : (saved >= 0 && saved < SKIM_TCI_RECEIVER_COUNT ? saved : 0);
}

void Window::configureDisplay()
{
    waterfall_->setVisible(waterfallAction_->isChecked());
    skim_wf_set_palette(settings_.integer("ui", "palette", 0));
    waterfall_->update();
    auto font = decoded_->font();
    font.setPointSize(std::clamp(settings_.integer("ui", "decode_font_pt", 11), 8, 32));
    decoded_->setFont(font);
    highlight_->keywords = settings_.flag("ui", "keyword_colours", true);
    highlight_->rehighlight();
}

void Window::configureServices()
{
    rbn_.reset();
    if (settings_.flag("rbn", "enabled", false)) {
        const auto call = settings_.string("rbn", "call").trimmed().toLatin1();
        if (!call.isEmpty()) {
            GError *error = nullptr;
            const int port = std::clamp(settings_.integer("rbn", "port", 7300), 1024, 65535);
            rbn_.reset(skim_rbn_feed_new(call.constData(), port, &error));
            if (error) {
                statusBar()->showMessage(QString::fromUtf8(error->message), 6000);
                g_error_free(error);
            }
        }
    }
    scp_.reset();
    if (settings_.flag("scp", "auto_update", true)) {
        const auto path = QFile::encodeName(configDir() + "/master.scp");
        scp_.reset(skim_scp_updater_new(path.constData(), [](const SkimScpOutcome *out, gpointer data) {
            auto *window = static_cast<Window *>(data);
            window->scpStatus_ = QString::fromUtf8(out->detail);
            if (out->result == SKIM_SCP_FAILED)
                qWarning("SCP: %s", out->detail);
            window->highlight_->rehighlight();
        }, this));
        if (scp_)
            skim_scp_updater_start(scp_.get(), 15);
    }
}

void Window::start()
{
    if (pipeline_)
        return;
    const auto server = settings_.string("tci", "server").trimmed().toUtf8();
    const auto dictionary = QFile::encodeName(configDir() + "/master.scp");
    const auto dataDir = QString::fromUtf8(g_get_user_data_dir()) + "/skimmer-for-linux-qt6";
    QDir().mkpath(dataDir);
    const int rx = receiver();
    setWindowTitle(tr("Skimmer for Linux (Qt 6) — RX %1").arg(rx));
    const auto suffix = rx ? QStringLiteral("-rx%1").arg(rx) : QString{};
    const auto log = QFile::encodeName(dataDir + "/decodes-" +
                                     QDate::currentDate().toString(Qt::ISODate) + suffix + ".log");
    const auto device = settings_.string("decode", "device", "cpu").toLatin1();
    const auto model = settings_.string("decode", "model").toUtf8();
    skim_decode_deepcw_set_device(device.constData());
    skim_decode_deepcw_set_model(model.constData());
    const int rate = settings_.integer("tci", "iq_rate", 192000);
    SkimPipelineConfig cfg{};
    cfg.server = server.constData();
    cfg.iq_rate = rate >= 0 && skim_tci_iq_rate_supported(rate) ? rate : 192000;
    cfg.receiver = rx;
    cfg.mode = settings_.string("decode", "mode") == "rtty" ? SKIM_PIPELINE_MODE_RTTY : SKIM_PIPELINE_MODE_CW;
    cfg.cw_engine = settings_.string("decode", "engine") == "deepcw" ? SKIM_CW_ENGINE_DEEPCW : SKIM_CW_ENGINE_V2;
    cfg.dict_path = QFile::exists(QFile::decodeName(dictionary)) ? dictionary.constData() : nullptr;
    cfg.decode_log_path = log.constData();
    cfg.rbn = rbn_.get();
    cfg.rbn_min_hearings = std::clamp(settings_.integer("rbn", "min_readings", 2), 1, 5);
    auto positiveOrOff = [this](const char *key, int fallback) {
        const int value = settings_.integer("rbn", key, fallback);
        return value > 0 ? value : -1;
    };
    cfg.rbn_settle_s = positiveOrOff("settle_s", 8);
    cfg.rbn_fresh_s = positiveOrOff("fresh_s", 120);
    cfg.rbn_twin_hz = positiveOrOff("twin_hz", 300);
    cfg.rbn_near_s = positiveOrOff("near_s", 300);
    cfg.rbn_fold_s = positiveOrOff("fold_s", 3600);
    pipeline_.reset(skim_pipeline_new(&cfg));
    auto *p = pipeline_.get();

    skim_pipeline_set_station_cb(p, [](const SkimStation *station, gpointer data) {
        Event e(Event::Station); e.station = *station;
        static_cast<Window *>(data)->post(std::move(e));
    }, this);
    skim_pipeline_set_station_gone_cb(p, [](const SkimStation *station, gpointer data) {
        Event e(Event::Gone); e.station = *station;
        static_cast<Window *>(data)->post(std::move(e));
    }, this);
    skim_pipeline_set_text_cb(p, [](double hz, const char *text, gpointer data) {
        Event e(Event::Text); e.frequency = hz; e.data = text;
        static_cast<Window *>(data)->post(std::move(e));
    }, this);
    skim_pipeline_set_over_cb(p, [](double hz, SkimPaneOpKind op, guint erase,
                                     const char *text, guint final, gpointer data) {
        Event e(Event::Over); e.frequency = hz; e.data = text; e.op = op; e.erase = erase; e.final = final;
        static_cast<Window *>(data)->post(std::move(e));
    }, this);
    skim_pipeline_set_spectrum_cb(p, [](const guint8 *row, guint bins, double center,
                                         double bin, gpointer data) {
        Event e(Event::Spectrum); e.frequency = center; e.bin = bin;
        e.data = QByteArray(reinterpret_cast<const char *>(row), bins);
        static_cast<Window *>(data)->post(std::move(e));
    }, this);
    skim_pipeline_set_vfo_cb(p, [](double hz, gpointer data) {
        Event e(Event::Vfo); e.frequency = hz;
        static_cast<Window *>(data)->post(std::move(e));
    }, this);
    skim_pipeline_set_state_cb(p, [](gboolean connected, const char *text, gpointer data) {
        Event e(Event::State); e.data = text; e.ok = connected;
        static_cast<Window *>(data)->post(std::move(e));
    }, this);

    const QString file = qEnvironmentVariable("SKIM_IQ_FILE");
    replaying_ = !file.isEmpty();
    if (replaying_) {
        QFile metadata(file + ".meta");
        QByteArray contents;
        if (metadata.open(QIODevice::ReadOnly))
            contents = metadata.readAll();
        auto replayValue = [&contents](const char *environment, const QString &field) {
            if (qEnvironmentVariableIsSet(environment))
                return qEnvironmentVariable(environment).toDouble();
            const QRegularExpression key(QStringLiteral("(?m)^%1:\\s*([^\\s]+)").arg(field));
            return key.match(QString::fromUtf8(contents)).captured(1).toDouble();
        };
        const double sampleRate = replayValue("SKIM_IQ_RATE", "rate_hz");
        const double center = replayValue("SKIM_IQ_CENTER", "center_hz");
        if (!std::isfinite(sampleRate) || !std::isfinite(center) || sampleRate <= 0 ||
            center <= 0 || !QFileInfo(file).isReadable() || QFileInfo(file).size() < 8 ||
            !skim_pipeline_start_offline(p, nullptr)) {
            link_->setText(tr("Cannot replay IQ file"));
            qWarning("Invalid IQ replay: %s", qPrintable(file));
            return;
        }
        skim_pipeline_set_spectrum_enabled(p, waterfallAction_->isChecked());
        ready_ = true;
        vfo_ = center;
        waterfall_->setVfo(center);
        link_->setText(tr("Replay · %1").arg(QFileInfo(file).fileName()));
        worker_ = std::jthread([this, file, sampleRate, center](std::stop_token token) {
            replay(token, file, sampleRate, center);
        });
    } else {
        link_->setText(tr("Connecting to %1 · RX %2").arg(
            server.isEmpty() ? QStringLiteral("sdr-for-linux") : QString::fromUtf8(server)).arg(rx));
        starting_ = true;
        worker_ = std::jthread([this, p] {
            GError *error = nullptr;
            Event result(Event::Started);
            result.ok = skim_pipeline_start(p, &error);
            if (error) {
                result.data = error->message;
                g_error_free(error);
            }
            post(std::move(result));
        });
    }
}

void Window::replay(std::stop_token token, const QString &path, double rate, double center)
{
    FILE *file = fopen(QFile::encodeName(path), "rb");
    if (file) {
        using Clock = std::chrono::steady_clock;
        std::array<float, 4096 * 2> samples;
        auto epoch = Clock::now();
        uint64_t frames = 0;
        while (!token.stop_requested()) {
            const size_t count = fread(samples.data(), sizeof(float) * 2, samples.size() / 2, file);
            if (!count) {
                if (ferror(file) || !frames || fseek(file, 0, SEEK_SET) != 0)
                    break;
                epoch = Clock::now();
                frames = 0;
                continue;
            }
            skim_pipeline_feed(pipeline_.get(), samples.data(), count, rate, center);
            frames += count;
            const auto deadline = epoch + std::chrono::duration<double>(frames / rate);
            while (!token.stop_requested() && Clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        fclose(file);
    }
    if (!token.stop_requested()) {
        Event failed(Event::State);
        failed.data = "Cannot read IQ replay";
        post(std::move(failed));
    }
}

void Window::stop()
{
    if (worker_.joinable()) {
        worker_.request_stop();
        worker_.join();
    }
    pipeline_.reset();
    ready_ = starting_ = false;
    {
        std::lock_guard lock(queueMutex_);
        queue_.clear();
        spectrumQueued_ = 0;
    }
    stations_.clear();
    tunedCall_.clear();
    tunedHz_ = vfo_ = 0;
    waterfall_->clear();
}

void Window::post(Event event)
{
    std::lock_guard lock(queueMutex_);
    if (event.kind == Event::Spectrum) {
        if (spectrumQueued_ == spectrumBacklog) {
            queue_.erase(std::find_if(queue_.begin(), queue_.end(), [](const Event &e) {
                return e.kind == Event::Spectrum;
            }));
            --spectrumQueued_;
        }
        ++spectrumQueued_;
    }
    queue_.push_back(std::move(event));
}

void Window::drain()
{
    std::deque<Event> batch;
    {
        std::lock_guard lock(queueMutex_);
        batch.swap(queue_);
        spectrumQueued_ = 0;
    }
    bool stationsChanged = false;
    bool textChanged = false;
    for (const Event &event : batch) {
        switch (event.kind) {
        case Event::Started:
            worker_.join();
            starting_ = false;
            if (!event.ok) {
                stop();
                link_->setText(tr("Searching for TCI server"));
                link_->setToolTip(QString::fromUtf8(event.data));
                return;
            }
            ready_ = true;
            vfo_ = skim_pipeline_vfo_hz(pipeline_.get());
            waterfall_->setVfo(vfo_);
            skim_pipeline_set_spectrum_enabled(pipeline_.get(), waterfallAction_->isChecked());
            skim_pipeline_set_spot_cq_only(pipeline_.get(), settings_.flag("spots", "cq_only", true));
            skim_pipeline_set_spot_round_hz(pipeline_.get(), std::max(0, settings_.integer("spots", "round_hz", 0)));
            link_->setToolTip(QString::fromUtf8(skim_pipeline_tci_endpoint(pipeline_.get())));
            stationsChanged = true;
            break;
        case Event::State:
            if (event.ok) {
                link_->setText(QString::fromUtf8(event.data));
            } else {
                const bool offline = replaying_;
                stop();
                refreshStations();
                refreshText();
                link_->setText(offline ? QString::fromUtf8(event.data) : tr("Connection lost · reconnecting"));
                return;
            }
            break;
        case Event::Station:
            stations_[QString::fromLatin1(event.station.call)] = event.station;
            stationsChanged = true;
            break;
        case Event::Gone:
            stations_.erase(QString::fromLatin1(event.station.call));
            stationsChanged = true;
            break;
        case Event::Text:
        case Event::Over: {
            auto *slot = skim_freq_table_get(histories_.get(), event.frequency, routeHz, g_get_monotonic_time());
            if (event.kind == Event::Text) {
                skim_pane_log_append(slot->log, event.data.constData());
            } else {
                const SkimPaneOp op{event.op, event.erase, event.final,
                                    const_cast<char *>(event.data.constData()), nullptr};
                skim_pane_log_apply(slot->log, &op);
            }
            const auto length = skim_pane_log_len(slot->log);
            if (length > historyLimit)
                skim_pane_log_trim_head(slot->log, length - historyLimit);
            const double hz = tunedHz_ > 0 ? tunedHz_ : vfo_;
            textChanged |= hz > 0 && std::abs(event.frequency - hz) <= (tunedHz_ > 0 ? routeHz : freeRouteHz);
            break;
        }
        case Event::Spectrum:
            if (waterfallAction_->isChecked())
                waterfall_->push(reinterpret_cast<const guint8 *>(event.data.constData()),
                                 event.data.size(), event.frequency, event.bin);
            break;
        case Event::Vfo:
            if (std::abs(vfo_ - event.frequency) > freeRouteHz)
                tunedCall_.clear();
            vfo_ = event.frequency;
            waterfall_->setVfo(vfo_);
            stationsChanged = true;
            break;
        }
    }
    if (stationsChanged) {
        resolve();
        refreshStations();
    }
    if (stationsChanged || textChanged)
        refreshText();
}

void Window::resolve()
{
    auto fixed = stations_.find(tunedCall_);
    if (fixed != stations_.end() && std::abs(fixed->second.freq_hz - vfo_) <= SKIM_STATION_MERGE_HZ) {
        tunedHz_ = fixed->second.freq_hz;
        return;
    }
    const SkimStation *freshest = nullptr;
    for (const auto &[call, station] : stations_) {
        if (std::abs(station.freq_hz - vfo_) <= SKIM_STATION_MERGE_HZ &&
            (!freshest || station.last_heard > freshest->last_heard))
            freshest = &station;
    }
    tunedCall_ = freshest ? QString::fromLatin1(freshest->call) : QString{};
    tunedHz_ = freshest ? freshest->freq_hz : 0;
}

void Window::refreshStations()
{
    std::vector<std::pair<QString, double>> rows;
    std::vector<SkimStation> waterfallStations;
    for (const auto &[call, station] : stations_) {
        if (strcmp(station.mode, "CW") == 0)
            rows.emplace_back(station.cq ? QStringLiteral("CQ ") + call : call, station.freq_hz);
        if (waterfallAction_->isChecked())
            waterfallStations.push_back(station);
    }
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) {
        return a.second != b.second ? a.second < b.second : a.first < b.first;
    });
    if (rows != shownCalls_) {
        stationView_->setRowCount(rows.size());
        for (size_t i = 0; i < rows.size(); ++i) {
            const QString values[] = {rows[i].first, QLocale().toString(rows[i].second / 1000, 'f', 3)};
            for (int col = 0; col < 2; ++col) {
                auto *cell = stationView_->item(i, col);
                if (!cell) {
                    cell = new QTableWidgetItem;
                    stationView_->setItem(i, col, cell);
                }
                cell->setText(values[col]);
            }
        }
        shownCalls_ = std::move(rows);
        syncBandDecodeRows();
    }
    stationEmpty_->setVisible(shownCalls_.empty());
    stationView_->setVisible(!shownCalls_.empty());
    waterfall_->setStations(std::move(waterfallStations), tunedHz_, [this](const SkimStation &station) {
        return ready_ && skim_dup_verdict_gray(skim_pipeline_dup_verdict(
                                  pipeline_.get(), station.call, station.freq_hz));
    });
}

QWidget *Window::makeBandDecodePane()
{
    auto *pane = new QWidget;
    pane->setMinimumWidth(300);
    auto *layout = new QVBoxLayout(pane);
    layout->setContentsMargins(8, 8, 8, 8);
    auto *header = new QHBoxLayout;
    auto *title = new QLabel(tr("CW decodes by callsign"));
    auto titleFont = title->font();
    titleFont.setBold(true);
    title->setFont(titleFont);
    header->addWidget(title, 1);
    auto *fontLabel = new QLabel(tr("&Text size"));
    bandDecodeFont_ = new QSpinBox;
    bandDecodeFont_->setAccessibleName(tr("CW decodes text size"));
    bandDecodeFont_->setRange(7, 24);
    bandDecodeFont_->setSuffix(tr(" pt"));
    bandDecodeFont_->setValue(settings_.integer("ui", "band_decode_font_pt", 9));
    fontLabel->setBuddy(bandDecodeFont_);
    header->addWidget(fontLabel);
    header->addWidget(bandDecodeFont_);
    layout->addLayout(header);

    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *contents = new QWidget;
    bandDecodeLayout_ = new QVBoxLayout(contents);
    bandDecodeLayout_->setContentsMargins(4, 4, 4, 4);
    bandDecodeEmpty_ = new QLabel(tr("No CW callsigns yet"));
    bandDecodeEmpty_->setAlignment(Qt::AlignCenter);
    bandDecodeLayout_->addWidget(bandDecodeEmpty_);
    bandDecodeLayout_->addStretch(1);
    scroll->setWidget(contents);
    layout->addWidget(scroll, 1);
    connect(bandDecodeFont_, &QSpinBox::valueChanged, this, [this](int value) {
        settings_.set("ui", "band_decode_font_pt", value);
        for (auto &[call, row] : bandDecodeRows_)
            applyBandDecodeFont(row.text);
        persist();
    });
    return pane;
}

void Window::applyBandDecodeFont(QLineEdit *text) const
{
    auto font = text->font();
    font.setPointSize(bandDecodeFont_->value());
    text->setFont(font);
}

void Window::syncBandDecodeRows()
{
    std::set<QString> visible;
    int position = 0;
    for (const auto &shown : shownCalls_) {
        const auto &display = shown.first;
        const auto call = display.startsWith("CQ ") ? display.mid(3) : display;
        visible.insert(call);
        auto entry = bandDecodeRows_.find(call);
        if (entry == bandDecodeRows_.end()) {
            auto *widget = new QWidget;
            auto *line = new QHBoxLayout(widget);
            line->setContentsMargins(4, 0, 4, 0);
            auto *name = new QLabel(call);
            name->setFixedWidth(82);
            auto bold = name->font();
            bold.setBold(true);
            name->setFont(bold);
            auto *text = new QLineEdit;
            text->setReadOnly(true);
            text->setFrame(false);
            text->setMinimumWidth(0);
            text->setAccessibleName(call);
            applyBandDecodeFont(text);
            line->addWidget(name);
            line->addWidget(text, 1);
            entry = bandDecodeRows_.emplace(call, BandDecodeRow{widget, text, {}}).first;
        }
        auto &row = entry->second;
        if (bandDecodeLayout_->indexOf(row.widget) != position)
            bandDecodeLayout_->insertWidget(position, row.widget);
        ++position;
    }
    std::erase_if(bandDecodeRows_, [&visible](const auto &entry) {
        if (visible.contains(entry.first))
            return false;
        delete entry.second.widget;
        return true;
    });
    bandDecodeEmpty_->setVisible(visible.empty());
}

void Window::refreshBandDecodes()
{
    for (auto &[call, row] : bandDecodeRows_) {
        const auto station = stations_.find(call);
        if (station == stations_.end())
            continue;
        const auto *slot = skim_freq_table_find(histories_.get(), station->second.freq_hz, routeHz);
        auto raw = slot ? QString::fromUtf8(skim_pane_log_text(slot->log)) : QString{};
        if (raw == row.shown)
            continue;

        row.shown = std::move(raw);
        QString next = row.shown;
        for (const auto character : {'\r', '\n', '\t'})
            next.replace(QLatin1Char(character), QLatin1Char(' '));
        const int position = row.text->cursorPosition();
        const int first = row.text->selectionStart();
        const int last = row.text->selectionEnd();
        const bool follow = !row.text->hasFocus() || (first < 0 && position == row.text->text().size());
        row.text->setText(next);
        if (!follow && first >= 0) {
            const int size = row.text->text().size();
            const int anchor = std::min(position == first ? last : first, size);
            row.text->setSelection(anchor, std::min(position, size) - anchor);
        } else {
            row.text->setCursorPosition(follow ? row.text->text().size()
                                              : std::min(position, int(row.text->text().size())));
        }
    }
}

SkimFreqSlot *Window::tunedHistory() const
{
    const double frequency = tunedHz_ > 0 ? tunedHz_ : vfo_;
    return frequency > 0 ? skim_freq_table_find(histories_.get(), frequency,
                        tunedHz_ > 0 ? routeHz : freeRouteHz) : nullptr;
}

void Window::clearTunedText()
{
    drain();
    if (auto *slot = tunedHistory())
        skim_pane_log_clear(slot->log);
    refreshText();
}

void Window::refreshText()
{
    const auto fixed = stations_.find(tunedCall_);
    if (fixed != stations_.end()) {
        const auto &s = fixed->second;
        tunedTitle_->setText(QStringLiteral("%1 · %2 %3 · %4 dB")
            .arg(tunedCall_, QString::number(s.speed, 'f', 0), strcmp(s.mode, "RTTY") == 0 ? "Bd" : "WPM",
                 QString::number(s.snr_db, 'f', 0)));
    } else {
        tunedTitle_->setText(tr("Tuned decode"));
    }
    const auto *slot = tunedHistory();
    const auto next = slot ? QString::fromUtf8(skim_pane_log_text(slot->log)) : QString{};
    const int draft = slot ? skim_pane_log_over_len(slot->log) - skim_pane_log_final_len(slot->log) : 0;
    const auto current = decoded_->toPlainText();
    if (next == current && draft == highlight_->draft)
        return;

    const bool follow = decoded_->verticalScrollBar()->value() == decoded_->verticalScrollBar()->maximum();
    highlight_->draft = draft;
    qsizetype prefix = 0;
    while (prefix < current.size() && prefix < next.size() && current[prefix] == next[prefix])
        ++prefix;
    if (current != next) {
        QTextCursor edit(decoded_->document());
        edit.setPosition(prefix);
        edit.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
        edit.insertText(next.mid(prefix));
    }
    highlight_->rehighlight();
    if (follow)
        decoded_->verticalScrollBar()->setValue(decoded_->verticalScrollBar()->maximum());
}

void Window::refreshStatus()
{
    if (!ready_) {
        statusBar()->showMessage(starting_ ? tr("Connecting") : tr("Waiting for IQ"));
        return;
    }
    QString stats = tr("%1 kHz  ·  %2 stations  ·  %3 spots  ·  %4 Mframes")
        .arg(QLocale().toString(vfo_ / 1000, 'f', 3))
        .arg(stations_.size()).arg(skim_pipeline_spots(pipeline_.get()))
        .arg(skim_pipeline_frames(pipeline_.get()) / 1000000);
    if (rbn_)
        stats += tr("  ·  Feed %1 (%2 clients)").arg(skim_rbn_feed_port(rbn_.get())).arg(skim_rbn_feed_clients(rbn_.get()));
    statusBar()->showMessage(stats);
    if (waterfallAction_->isChecked())
        refreshStations();
    highlight_->rehighlight();
}

void Window::tune(const QString &call, double hz)
{
    if (!ready_ || hz <= 0)
        return;
    skim_pipeline_tune(pipeline_.get(), hz);
    skim_pipeline_spot_clicked(pipeline_.get(), call.toLatin1().constData(), hz);
    if (replaying_) {
        vfo_ = hz;
        waterfall_->setVfo(hz);
    }
    tunedCall_ = call;
    tunedHz_ = hz;
    refreshStations();
    refreshText();
}

void Window::preferences()
{
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Skimmer Preferences"));
    auto *layout = new QVBoxLayout(&dialog);
    auto *tabs = new QTabWidget;
    layout->addWidget(tabs);
    auto form = [tabs](const QString &title) {
        auto *page = new QWidget;
        auto *grid = new QFormLayout(page);
        tabs->addTab(page, title);
        return grid;
    };
    auto combo = [](QFormLayout *grid, const QString &title, const QStringList &names) {
        auto *box = new QComboBox;
        box->addItems(names);
        grid->addRow(title, box);
        return box;
    };
    auto line = [this](QFormLayout *grid, const QString &title, const char *group, const char *key) {
        auto *field = new QLineEdit(settings_.string(group, key));
        grid->addRow(title, field);
        return field;
    };
    auto flag = [this](QFormLayout *grid, const QString &title, const char *group, const char *key, bool fallback) {
        auto *box = new QCheckBox;
        box->setChecked(settings_.flag(group, key, fallback));
        grid->addRow(title, box);
        return box;
    };
    auto spin = [this](QFormLayout *grid, const QString &title, const char *group, const char *key,
                       int fallback, int low, int high) {
        auto *box = new QSpinBox;
        box->setRange(low, high);
        box->setValue(settings_.integer(group, key, fallback));
        grid->addRow(title, box);
        return box;
    };

    auto *radio = form(tr("Radio"));
    auto *server = line(radio, tr("TCI server"), "tci", "server");
    server->setPlaceholderText(tr("Automatic discovery"));
    auto *rx = combo(radio, tr("Receiver"), {});
    for (int index = 0; index < SKIM_TCI_RECEIVER_COUNT; ++index)
        rx->addItem(tr("RX %1").arg(index), index);
    rx->setCurrentIndex(receiver());
    rx->setEnabled(skim_tci_receiver_override() < 0);
    auto *rate = combo(radio, tr("IQ rate"), {});
    for (const int hz : {0, 24000, 48000, 96000, 192000, 384000})
        rate->addItem(hz ? tr("%1 kHz").arg(hz / 1000) : tr("Server rate"), hz);
    rate->setCurrentIndex(std::max(0, rate->findData(settings_.integer("tci", "iq_rate", 192000))));

    auto *decoding = form(tr("Decoding"));
    auto *mode = combo(decoding, tr("Mode"), {"CW", "RTTY"});
    mode->setCurrentIndex(settings_.string("decode", "mode") == "rtty");
    auto *engine = combo(decoding, tr("CW engine"), {tr("Classical (v2)"), tr("DeepCW (neural)")});
    engine->setCurrentIndex(settings_.string("decode", "engine") == "deepcw");
    auto *device = combo(decoding, tr("DeepCW device"), {"CPU", "CUDA"});
    device->setCurrentIndex(settings_.string("decode", "device") == "cuda");
    auto *model = combo(decoding, tr("DeepCW model"), {});
    model->addItem(tr("Strongest installed"), QString{});
    GPtrArray *models = skim_decode_deepcw_models(nullptr);
    for (guint i = 0; i < models->len; ++i) {
        const auto *file = static_cast<const SkimDeepcwModelFile *>(g_ptr_array_index(models, i));
        model->addItem(QStringLiteral("%1 · %2").arg(QString::fromUtf8(file->kind),
                                                      QString::fromUtf8(file->file)), QString::fromUtf8(file->file));
    }
    g_ptr_array_unref(models);
    const auto savedModel = settings_.string("decode", "model");
    if (!savedModel.isEmpty() && model->findData(savedModel) < 0)
        model->addItem(savedModel, savedModel);
    model->setCurrentIndex(std::max(0, model->findData(savedModel)));
    auto updateNeuralOptions = [engine, device, model] {
        device->setEnabled(engine->currentIndex() == 1);
        model->setEnabled(engine->currentIndex() == 1);
    };
    connect(engine, &QComboBox::currentIndexChanged, &dialog, updateNeuralOptions);
    updateNeuralOptions();
    auto *scp = flag(decoding, tr("Keep MASTER.SCP current"), "scp", "auto_update", true);
    decoding->addRow(tr("Loaded callsigns"), new QLabel(QString::number(skim_callsign_dict_size())));

    auto *spots = form(tr("Spots"));
    auto *cq = flag(spots, tr("Spot CQ only"), "spots", "cq_only", true);
    auto *round = combo(spots, tr("Spot frequency step"), {});
    for (const int step : {0, 10, 20, 50, 100})
        round->addItem(step ? tr("%1 Hz").arg(step) : tr("Exact"), step);
    round->setCurrentIndex(std::max(0, round->findData(settings_.integer("spots", "round_hz", 0))));
    auto *feed = flag(spots, tr("Telnet spot feed"), "rbn", "enabled", false);
    auto *call = line(spots, tr("Operator callsign"), "rbn", "call");
    auto *port = spin(spots, tr("Telnet port"), "rbn", "port", 7300, 1024, 65535);
    auto *readings = spin(spots, tr("Readings before a spot"), "rbn", "min_readings", 2, 1, 5);
    auto *settle = spin(spots, tr("Hold before first spot (s)"), "rbn", "settle_s", 8, 0, 300);
    auto *fresh = spin(spots, tr("Read within (s)"), "rbn", "fresh_s", 120, 0, 600);
    auto *twin = spin(spots, tr("Look-alike radius (Hz)"), "rbn", "twin_hz", 300, 0, 2000);
    auto *near = spin(spots, tr("Look-alike retention (s)"), "rbn", "near_s", 300, 0, 1800);
    auto *fold = spin(spots, tr("Fold window (s)"), "rbn", "fold_s", 3600, 0, 7200);

    auto *display = form(tr("Display"));
    auto *font = spin(display, tr("Decode font size"), "ui", "decode_font_pt", 11, 8, 32);
    auto *keywords = flag(display, tr("Colour CW keywords"), "ui", "keyword_colours", true);
    auto *colors = combo(display, tr("Waterfall palette"), {});
    for (int i = 0; i < skim_wf_palette_count(); ++i)
        colors->addItem(QString::fromUtf8(skim_wf_palette_name(i)));
    colors->setCurrentIndex(std::clamp(settings_.integer("ui", "palette", 0), 0, colors->count() - 1));

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        SkimTciEndpoint endpoint{};
        if (!server->text().trimmed().isEmpty() &&
            !skim_tci_endpoint_parse(server->text().trimmed().toUtf8().constData(), &endpoint)) {
            QMessageBox::warning(&dialog, tr("Invalid TCI server"), tr("Enter ws://host:port or unix:/path."));
            tabs->setCurrentIndex(0);
            server->setFocus();
            return;
        }
        if (feed->isChecked() && call->text().trimmed().isEmpty()) {
            QMessageBox::warning(&dialog, tr("Operator callsign required"), tr("Enter your callsign to enable the telnet feed."));
            tabs->setCurrentIndex(2);
            call->setFocus();
            return;
        }
        dialog.accept();
    });
    if (dialog.exec() != QDialog::Accepted)
        return;

    const auto newServer = server->text().trimmed();
    const auto newMode = mode->currentText().toLower();
    const QString newEngine = engine->currentIndex() ? "deepcw" : "v2";
    const auto newDevice = device->currentText().toLower();
    const auto newModel = model->currentData().toString();
    const int newReceiver = rx->currentData().toInt();
    const bool receiverChanged = newReceiver != receiver();
    const bool servicesChanged = feed->isChecked() != settings_.flag("rbn", "enabled", false) ||
        call->text().trimmed().toUpper() != settings_.string("rbn", "call") ||
        port->value() != settings_.integer("rbn", "port", 7300);
    const bool restart = servicesChanged || receiverChanged || newServer != settings_.string("tci", "server") ||
        rate->currentData().toInt() != settings_.integer("tci", "iq_rate", 192000) ||
        newMode != settings_.string("decode", "mode", "cw") ||
        newEngine != settings_.string("decode", "engine", "v2") ||
        newDevice != settings_.string("decode", "device", "cpu") ||
        newModel != settings_.string("decode", "model") ||
        readings->value() != settings_.integer("rbn", "min_readings", 2) ||
        settle->value() != settings_.integer("rbn", "settle_s", 8) ||
        fresh->value() != settings_.integer("rbn", "fresh_s", 120) ||
        twin->value() != settings_.integer("rbn", "twin_hz", 300) ||
        near->value() != settings_.integer("rbn", "near_s", 300) ||
        fold->value() != settings_.integer("rbn", "fold_s", 3600);
    const bool scpChanged = scp->isChecked() != settings_.flag("scp", "auto_update", true);

    settings_.set("tci", "server", newServer);
    if (skim_tci_receiver_override() < 0)
        settings_.set("tci", "receiver", newReceiver);
    settings_.set("tci", "iq_rate", rate->currentData().toInt());
    settings_.set("decode", "mode", newMode);
    settings_.set("decode", "engine", newEngine);
    settings_.set("decode", "device", newDevice);
    settings_.set("decode", "model", newModel);
    settings_.setFlag("scp", "auto_update", scp->isChecked());
    settings_.setFlag("spots", "cq_only", cq->isChecked());
    settings_.set("spots", "round_hz", round->currentData().toInt());
    settings_.setFlag("rbn", "enabled", feed->isChecked());
    settings_.set("rbn", "call", call->text().trimmed().toUpper());
    settings_.set("rbn", "port", port->value());
    settings_.set("rbn", "min_readings", readings->value());
    settings_.set("rbn", "settle_s", settle->value());
    settings_.set("rbn", "fresh_s", fresh->value());
    settings_.set("rbn", "twin_hz", twin->value());
    settings_.set("rbn", "near_s", near->value());
    settings_.set("rbn", "fold_s", fold->value());
    settings_.set("ui", "decode_font_pt", font->value());
    settings_.setFlag("ui", "keyword_colours", keywords->isChecked());
    settings_.set("ui", "palette", colors->currentIndex());
    persist();
    configureDisplay();
    if (restart || scpChanged) {
        stop();
        if (receiverChanged)
            histories_.reset(skim_freq_table_new(1024));
        if (restart)
            skim_decode_deepcw_reset();
        refreshStations();
        refreshText();
        configureServices();
        start();
    } else if (ready_ && !replaying_) {
        skim_pipeline_set_spot_cq_only(pipeline_.get(), cq->isChecked());
        skim_pipeline_set_spot_round_hz(pipeline_.get(), round->currentData().toUInt());
    }
}

void Window::about()
{
    QString information = tr("Skimmer for Linux %1\nQt %2 · GPL-3.0-or-later")
                              .arg(SKIMMER_VERSION, qVersion());
    if (ready_)
        information += tr("\nDecoder: %1").arg(QString::fromUtf8(skim_pipeline_cw_engine_name(pipeline_.get())));
    if (!scpStatus_.isEmpty())
        information += tr("\nMASTER.SCP: %1").arg(scpStatus_);
    QMessageBox::about(this, tr("About Skimmer for Linux"), information.toHtmlEscaped().replace('\n', "<br>"));
}
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i) {
        const QByteArray argument(argv[i]);
        if (argument == "--version" || argument == "-v") {
            std::printf("skimmer-for-linux-qt6 %s (Qt %s)\n", SKIMMER_VERSION, qVersion());
            return 0;
        }
        if (argument == "--help" || argument == "-h") {
            std::puts("Usage: skimmer-for-linux-qt6 [--version | --help]");
            return 0;
        }
    }

    QGuiApplication::setDesktopFileName(applicationId);
    QApplication app(argc, argv);
    app.setApplicationName(applicationId);
    app.setApplicationDisplayName("Skimmer for Linux (Qt 6)");
    app.setWindowIcon(QIcon::fromTheme("cz.ok1br.skimmer_for_linux"));
    const int override = skim_tci_receiver_override();
    const auto instance = override >= 0 ? configDir() + QStringLiteral("#rx%1").arg(override) : configDir();
    const auto hash = QCryptographicHash::hash(instance.toUtf8(), QCryptographicHash::Sha256).toHex().left(16);
    const auto endpoint = QString::fromUtf8(g_get_user_runtime_dir()) + "/skimmer-" + QString::fromLatin1(hash);
    QLockFile lock(endpoint + ".lock");
    lock.setStaleLockTime(0);
    if (!lock.tryLock()) {
        QLocalSocket other;
        other.connectToServer(endpoint);
        if (other.waitForConnected(1500))
            return 0;
        qWarning("Skimmer is already starting or its runtime directory is unavailable");
        return 1;
    }

    QLocalServer server;
    server.setSocketOptions(QLocalServer::UserAccessOption);
    QLocalServer::removeServer(endpoint);
    if (!server.listen(endpoint)) {
        qWarning("Could not register Skimmer's launch socket: %s", qPrintable(server.errorString()));
        return 1;
    }
    seedQtProfile();
    Window window;
    QObject::connect(&server, &QLocalServer::newConnection, &window, [&] {
        while (auto *client = server.nextPendingConnection())
            client->deleteLater();
        if (window.isMinimized())
            window.showNormal();
        window.raise();
        window.activateWindow();
    });
    window.show();
    return app.exec();
}
