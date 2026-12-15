#include "settings-dialog.hpp"

#include <obs-module.h>

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QProgressBar>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <filesystem>

namespace sg {

namespace {

QString T(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

QSpinBox *spin(QWidget *parent, int lo, int hi, int value, const QString &suffix = {})
{
	auto *s = new QSpinBox(parent);
	s->setRange(lo, hi);
	s->setValue(value);
	if (!suffix.isEmpty())
		s->setSuffix(suffix);
	return s;
}

const char *kRulesTemplate = R"(# One section per category. Matching words are flagged on the timeline.
# action:   review (ask me) | cut | mute | bleep
# deadline: what happens to an unanswered review: cut | mute | hold | allow
#
# [profanity]
# action = bleep
# pad_ms = 150
# words = darn, heck*, "oh no"
#
# Other languages: write words as you would type them. With
# "match = sounds-like" a Roman spelling also matches Devanagari and the
# usual mishearings (k/g, t/d, b/m, ch/chh, e/i, u/o):
# [hindi]
# action = bleep
# match = sounds-like
# words = "kutte ke bacche", madarchod, chutiy*
#
# [personal-info]
# action = review
# deadline = cut
# regex = ^\d{3}-?\d{4}$
)";

} // namespace

SettingsDialog::SettingsDialog(QWidget *parent) : QDialog(parent)
{
	setWindowTitle(T("StreamGuard.Settings.Title"));
	const PluginSettings s = Controller::instance().settings();
	auto *tabs = new QTabWidget(this);

	// --- Stream -------------------------------------------------------------
	auto *stream = new QWidget(tabs);
	auto *sf = new QFormLayout(stream);
	encoder_ = new QComboBox(stream);
	const char *id = nullptr;
	for (size_t i = 0; obs_enum_encoder_types(i, &id); ++i) {
		if (obs_get_encoder_type(id) != OBS_ENCODER_VIDEO)
			continue;
		if (obs_get_encoder_caps(id) & (OBS_ENCODER_CAP_DEPRECATED | OBS_ENCODER_CAP_INTERNAL))
			continue;
		const std::string codec = obs_get_encoder_codec(id) ? obs_get_encoder_codec(id) : "";
		if (codec != "h264" && codec != "hevc" && codec != "av1")
			continue;
		encoder_->addItem(QString("%1 (%2)").arg(QString::fromUtf8(obs_encoder_get_display_name(id)),
							 QString::fromStdString(codec).toUpper()),
				  QString::fromUtf8(id));
	}
	const int cur = encoder_->findData(QString::fromStdString(s.videoEncoderId));
	if (cur >= 0)
		encoder_->setCurrentIndex(cur);
	sf->addRow(T("StreamGuard.Settings.Encoder"), encoder_);
	sf->addRow(T("StreamGuard.Settings.VideoBitrate"), videoBitrate_ = spin(stream, 500, 50000, s.videoBitrateKbps, " kbps"));
	sf->addRow(T("StreamGuard.Settings.AudioBitrate"), audioBitrate_ = spin(stream, 64, 320, s.audioBitrateKbps, " kbps"));
	sf->addRow(T("StreamGuard.Settings.Keyint"), keyint_ = spin(stream, 1, 4, s.keyframeIntervalSec, " s"));
	sf->addRow(T("StreamGuard.Settings.Panic"), panic_ = spin(stream, 1, 60, s.panicSeconds, " s"));
	destinations_ = new QPlainTextEdit(stream);
	destinations_->setPlaceholderText("rtmp://live.example.com/app/STREAM-KEY");
	for (const auto &u : s.extraDestinations)
		destinations_->appendPlainText(QString::fromStdString(u));
	sf->addRow(T("StreamGuard.Settings.Destinations"), destinations_);
	tabs->addTab(stream, T("StreamGuard.Settings.TabStream"));

	// --- Moderation ---------------------------------------------------------
	auto *mod = new QWidget(tabs);
	auto *mf = new QFormLayout(mod);
	gatePolicy_ = new QComboBox(mod);
	gatePolicy_->addItem(T("StreamGuard.Policy.Cut"), static_cast<int>(GatePolicy::Cut));
	gatePolicy_->addItem(T("StreamGuard.Policy.Mute"), static_cast<int>(GatePolicy::Mute));
	gatePolicy_->addItem(T("StreamGuard.Policy.Hold"), static_cast<int>(GatePolicy::Hold));
	gatePolicy_->addItem(T("StreamGuard.Policy.Allow"), static_cast<int>(GatePolicy::Allow));
	gatePolicy_->setCurrentIndex(gatePolicy_->findData(s.gatePolicy));
	mf->addRow(T("StreamGuard.Settings.GatePolicy"), gatePolicy_);
	failSafe_ = new QComboBox(mod);
	failSafe_->addItem(T("StreamGuard.FailSafe.Drop"), static_cast<int>(FailSafe::Drop));
	failSafe_->addItem(T("StreamGuard.FailSafe.Hold"), static_cast<int>(FailSafe::Hold));
	failSafe_->addItem(T("StreamGuard.FailSafe.Air"), static_cast<int>(FailSafe::AirOriginal));
	failSafe_->setCurrentIndex(failSafe_->findData(s.failSafe));
	mf->addRow(T("StreamGuard.Settings.FailSafe"), failSafe_);
	mf->addRow(T("StreamGuard.Settings.MaxHold"), maxHold_ = spin(mod, 0, 60, s.maxHoldSeconds, " s"));
	refillMode_ = new QComboBox(mod);
	refillMode_->addItem(T("StreamGuard.Refill.Gradual"), static_cast<int>(RefillMode::Gradual));
	refillMode_->addItem(T("StreamGuard.Refill.AtCut"), static_cast<int>(RefillMode::AtCut));
	refillMode_->addItem(T("StreamGuard.Refill.Manual"), static_cast<int>(RefillMode::Manual));
	refillMode_->setCurrentIndex(std::max(0, refillMode_->findData(s.refillMode)));
	refillMode_->setToolTip(T("StreamGuard.Refill.Tip"));
	mf->addRow(T("StreamGuard.Settings.Refill"), refillMode_);
	refillChunk_ = spin(mod, 100, 5000, s.refillChunkMs, " ms");
	refillChunk_->setSingleStep(100);
	mf->addRow(T("StreamGuard.Settings.RefillChunk"), refillChunk_);
	refillInterval_ = spin(mod, 1, 120, s.refillIntervalSec, " s");
	mf->addRow(T("StreamGuard.Settings.RefillInterval"), refillInterval_);
	auto gradualOnly = [this] {
		const bool g = refillMode_->currentData().toInt() == static_cast<int>(RefillMode::Gradual);
		refillChunk_->setEnabled(g);
		refillInterval_->setEnabled(g);
	};
	connect(refillMode_, &QComboBox::currentIndexChanged, this, gradualOnly);
	gradualOnly();
	tabs->addTab(mod, T("StreamGuard.Settings.TabModeration"));

	// --- Keywords -----------------------------------------------------------
	auto *kw = new QWidget(tabs);
	auto *kl = new QVBoxLayout(kw);
	rules_ = new QPlainTextEdit(kw);
	rules_->setPlainText(s.rulesText.empty() ? QString::fromUtf8(kRulesTemplate) : QString::fromStdString(s.rulesText));
	QFont mono("Consolas");
	mono.setStyleHint(QFont::Monospace);
	rules_->setFont(mono);
	kl->addWidget(rules_, 1);
	rulesStatus_ = new QLabel(kw);
	rulesStatus_->setWordWrap(true);
	kl->addWidget(rulesStatus_);
	auto *af = new QFormLayout;
	asrEnabled_ = new QCheckBox(T("StreamGuard.Settings.AsrHint"), kw);
	asrEnabled_->setChecked(s.asrEnabled);
	if (!Transcriber::available()) {
		asrEnabled_->setEnabled(false);
		asrEnabled_->setText(T("StreamGuard.Asr.Unavailable"));
	}
	af->addRow(T("StreamGuard.Settings.Asr"), asrEnabled_);
	// Language: everything the recogniser knows, plus auto-detection.
	asrLanguage_ = new QComboBox(kw);
	asrLanguage_->addItem(T("StreamGuard.Settings.AsrAutoLanguage"), QString("auto"));
	auto langs = Transcriber::languages();
	std::sort(langs.begin(), langs.end(), [](const auto &a, const auto &b) { return a.second < b.second; });
	for (const auto &[code, name] : langs) {
		QString label = QString::fromStdString(name);
		if (!label.isEmpty())
			label[0] = label[0].toUpper();
		asrLanguage_->addItem(QString("%1 (%2)").arg(label, QString::fromStdString(code)), QString::fromStdString(code));
	}
	const QString curLang = QString::fromStdString(s.asrLanguage.empty() ? "en" : s.asrLanguage);
	if (asrLanguage_->findData(curLang) < 0)
		asrLanguage_->addItem(curLang, curLang);
	asrLanguage_->setCurrentIndex(asrLanguage_->findData(curLang));
	af->addRow(T("StreamGuard.Settings.AsrLanguage"), asrLanguage_);

	// Model: the official catalog (downloadable here) or a file of your own.
	asrModelPick_ = new QComboBox(kw);
	for (const SpeechModel &m : speechModels())
		asrModelPick_->addItem(QString(), QString::fromUtf8(m.id));
	asrModelPick_->addItem(T("StreamGuard.Settings.AsrCustomModel"), QString("custom"));
	af->addRow(T("StreamGuard.Settings.AsrModel"), asrModelPick_);
	auto *modelRow = new QHBoxLayout;
	asrModel_ = new QLineEdit(QString::fromStdString(s.asrModelPath), kw);
	asrModel_->setPlaceholderText("ggml-base.en.bin");
	auto *browse = new QPushButton(T("StreamGuard.Settings.Browse"), kw);
	modelRow->addWidget(asrModel_, 1);
	modelRow->addWidget(browse);
	af->addRow(QString(), modelRow);
	auto *dlRow = new QHBoxLayout;
	downloadButton_ = new QPushButton(T("StreamGuard.Settings.Download"), kw);
	downloadProgress_ = new QProgressBar(kw);
	downloadProgress_->setTextVisible(true);
	downloadProgress_->hide();
	dlRow->addWidget(downloadButton_);
	dlRow->addWidget(downloadProgress_, 1);
	af->addRow(QString(), dlRow);
	modelStatus_ = new QLabel(kw);
	modelStatus_->setWordWrap(true);
	af->addRow(QString(), modelStatus_);
	if (const SpeechModel *m = speechModelForPath(s.asrModelPath))
		asrModelPick_->setCurrentIndex(asrModelPick_->findData(QString::fromUtf8(m->id)));
	else if (!s.asrModelPath.empty())
		asrModelPick_->setCurrentIndex(asrModelPick_->findData(QString("custom")));
	else
		asrModelPick_->setCurrentIndex(asrModelPick_->findData(QString("base")));
	downloadTimer_ = new QTimer(this);
	downloadTimer_->setInterval(200);
	connect(downloadTimer_, &QTimer::timeout, this, &SettingsDialog::pollDownload);
	connect(asrModelPick_, &QComboBox::currentIndexChanged, this, &SettingsDialog::modelPicked);
	connect(asrLanguage_, &QComboBox::currentIndexChanged, this, &SettingsDialog::updateModelStatus);
	connect(downloadButton_, &QPushButton::clicked, this, &SettingsDialog::downloadModel);
	connect(asrModel_, &QLineEdit::textChanged, this, &SettingsDialog::updateModelStatus);
	refreshModelList();
	modelPicked();
	af->addRow(T("StreamGuard.Settings.AsrThreads"), asrThreads_ = spin(kw, 1, 32, s.asrThreads));
	kl->addLayout(af);
	tabs->addTab(kw, T("StreamGuard.Settings.TabKeywords"));
	connect(browse, &QPushButton::clicked, this, &SettingsDialog::browseModel);
	connect(rules_, &QPlainTextEdit::textChanged, this, &SettingsDialog::checkRules);

	// --- Memory -------------------------------------------------------------
	auto *mem = new QWidget(tabs);
	auto *memf = new QFormLayout(mem);
	memf->addRow(T("StreamGuard.Settings.RamLimit"), ramLimit_ = spin(mem, 0, 65536, s.ramLimitMB, " MB"));
	auto *spillRow = new QHBoxLayout;
	spillDir_ = new QLineEdit(QString::fromStdString(s.spillDir), mem);
	spillDir_->setPlaceholderText(T("StreamGuard.Settings.SpillDefault"));
	auto *spillBrowse = new QPushButton(T("StreamGuard.Settings.Browse"), mem);
	spillRow->addWidget(spillDir_, 1);
	spillRow->addWidget(spillBrowse);
	memf->addRow(T("StreamGuard.Settings.SpillDir"), spillRow);
	memf->addRow(T("StreamGuard.Settings.MaxBuffer"), maxBuffer_ = spin(mem, 0, 262144, s.maxBufferMB, " MB"));
	overflow_ = new QComboBox(mem);
	overflow_->addItem(T("StreamGuard.Overflow.Stop"), static_cast<int>(OverflowPolicy::StopOutput));
	overflow_->addItem(T("StreamGuard.Overflow.Drop"), static_cast<int>(OverflowPolicy::DropOldest));
	overflow_->setCurrentIndex(overflow_->findData(s.overflowPolicy));
	memf->addRow(T("StreamGuard.Settings.Overflow"), overflow_);
	tabs->addTab(mem, T("StreamGuard.Settings.TabMemory"));
	connect(spillBrowse, &QPushButton::clicked, this, &SettingsDialog::browseSpill);

	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
	connect(buttons, &QDialogButtonBox::accepted, this, &SettingsDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
	auto *root = new QVBoxLayout(this);
	root->addWidget(tabs, 1);
	root->addWidget(buttons);
	resize(620, 520);
	checkRules();
}

void SettingsDialog::checkRules()
{
	std::string err;
	const RuleSet rs = RuleSet::parse(rules_->toPlainText().toStdString(), &err);
	if (!err.empty())
		rulesStatus_->setText("<span style='color:#ff6060'>" + QString::fromStdString(err).toHtmlEscaped() + "</span>");
	else
		rulesStatus_->setText(T("StreamGuard.Settings.RulesOk").arg(rs.rules().size()));
}

std::string SettingsDialog::modelsDir()
{
	char *p = obs_module_config_path("models");
	std::string dir = p ? p : "";
	bfree(p);
	return dir;
}

void SettingsDialog::refreshModelList()
{
	namespace fs = std::filesystem;
	const std::string dir = modelsDir();
	for (int i = 0; i < asrModelPick_->count(); ++i) {
		const SpeechModel *m = findSpeechModel(asrModelPick_->itemData(i).toString().toStdString());
		if (!m)
			continue;
		const std::string file = dir + "/" + speechModelFile(*m);
		std::error_code ec;
		const bool have = fs::exists(fs::path(std::u8string(file.begin(), file.end())), ec);
		asrModelPick_->setItemText(i, QString("%1  -  %2 (%3)%4")
						      .arg(QString::fromUtf8(m->id), QString::fromUtf8(m->description),
							   QString::fromUtf8(m->size),
							   have ? "  " + T("StreamGuard.Settings.Downloaded") : QString()));
	}
}

void SettingsDialog::modelPicked()
{
	const QString id = asrModelPick_->currentData().toString();
	const bool custom = id == "custom";
	asrModel_->setEnabled(custom);
	if (const SpeechModel *m = findSpeechModel(id.toStdString()))
		asrModel_->setText(QString::fromUtf8((modelsDir() + "/" + speechModelFile(*m)).c_str()));
	updateModelStatus();
}

void SettingsDialog::updateModelStatus()
{
	namespace fs = std::filesystem;
	const bool busy = downloader_.state() == ModelDownloader::State::Downloading ||
			  downloader_.state() == ModelDownloader::State::Verifying;
	const SpeechModel *m = findSpeechModel(asrModelPick_->currentData().toString().toStdString());
	const std::string path = asrModel_->text().trimmed().toStdString();
	std::error_code ec;
	const bool have = !path.empty() && fs::exists(fs::path(std::u8string(path.begin(), path.end())), ec);
	downloadButton_->setVisible(m != nullptr);
	downloadButton_->setText(busy ? T("StreamGuard.Settings.CancelDownload")
				      : have ? T("StreamGuard.Settings.Redownload")
					     : T("StreamGuard.Settings.Download"));
	QStringList notes;
	if (busy)
		return;
	if (!have)
		notes << T(m ? "StreamGuard.Settings.ModelMissing" : "StreamGuard.Settings.ModelPickFile");
	const QString lang = asrLanguage_->currentData().toString();
	if (m && m->englishOnly && lang != "en")
		notes << "<span style='color:#ffc000'>" + T("StreamGuard.Settings.ModelEnglishOnly") + "</span>";
	modelStatus_->setText(notes.join("<br>"));
}

void SettingsDialog::downloadModel()
{
	const auto st = downloader_.state();
	if (st == ModelDownloader::State::Downloading || st == ModelDownloader::State::Verifying) {
		downloader_.cancel();
		return;
	}
	const SpeechModel *m = findSpeechModel(asrModelPick_->currentData().toString().toStdString());
	if (!m)
		return;
	const std::string dest = modelsDir() + "/" + speechModelFile(*m);
	downloader_.start(speechModelUrl(*m), dest, m->sha1);
	downloadProgress_->setRange(0, 0);
	downloadProgress_->show();
	asrModelPick_->setEnabled(false);
	modelStatus_->setText(T("StreamGuard.Settings.Downloading").arg(QString::fromUtf8(m->id)));
	downloadTimer_->start();
	updateModelStatus();
}

void SettingsDialog::pollDownload()
{
	const auto st = downloader_.state();
	const double mb = static_cast<double>(downloader_.received()) / (1024.0 * 1024.0);
	if (st == ModelDownloader::State::Downloading) {
		if (downloader_.total()) {
			downloadProgress_->setRange(0, 1000);
			downloadProgress_->setValue(static_cast<int>(downloader_.received() * 1000 / downloader_.total()));
			downloadProgress_->setFormat(QString("%1 / %2 MB")
							     .arg(mb, 0, 'f', 0)
							     .arg(static_cast<double>(downloader_.total()) / (1024.0 * 1024.0), 0, 'f', 0));
		}
		return;
	}
	if (st == ModelDownloader::State::Verifying) {
		downloadProgress_->setRange(0, 0);
		modelStatus_->setText(T("StreamGuard.Settings.Verifying"));
		return;
	}
	downloadTimer_->stop();
	downloader_.wait();
	downloadProgress_->hide();
	asrModelPick_->setEnabled(true);
	refreshModelList();
	modelPicked();
	if (st == ModelDownloader::State::Done)
		modelStatus_->setText(T("StreamGuard.Settings.DownloadDone"));
	else if (st == ModelDownloader::State::Failed)
		modelStatus_->setText("<span style='color:#ff6060'>" +
				      T("StreamGuard.Settings.DownloadFailed").arg(QString::fromStdString(downloader_.error()).toHtmlEscaped()) +
				      "</span>");
}

void SettingsDialog::reject()
{
	downloader_.cancel();
	QDialog::reject();
}

void SettingsDialog::browseModel()
{
	const QString f = QFileDialog::getOpenFileName(this, T("StreamGuard.Settings.AsrModel"), asrModel_->text(),
						       "Whisper models (*.bin);;All files (*)");
	if (!f.isEmpty())
		asrModel_->setText(f);
}

void SettingsDialog::browseSpill()
{
	const QString d = QFileDialog::getExistingDirectory(this, T("StreamGuard.Settings.SpillDir"), spillDir_->text());
	if (!d.isEmpty())
		spillDir_->setText(d);
}

void SettingsDialog::accept()
{
	const auto dl = downloader_.state();
	if ((dl == ModelDownloader::State::Downloading || dl == ModelDownloader::State::Verifying) &&
	    QMessageBox::question(this, windowTitle(), T("StreamGuard.Settings.DownloadRunning")) != QMessageBox::Yes)
		return;
	downloader_.cancel();
	std::string err;
	RuleSet::parse(rules_->toPlainText().toStdString(), &err);
	if (!err.empty() &&
	    QMessageBox::question(this, windowTitle(), T("StreamGuard.Settings.RulesInvalid").arg(QString::fromStdString(err))) !=
		    QMessageBox::Yes)
		return;

	Controller &c = Controller::instance();
	PluginSettings s = c.settings();
	if (encoder_->currentIndex() >= 0)
		s.videoEncoderId = encoder_->currentData().toString().toStdString();
	s.videoBitrateKbps = videoBitrate_->value();
	s.audioBitrateKbps = audioBitrate_->value();
	s.keyframeIntervalSec = keyint_->value();
	s.panicSeconds = panic_->value();
	s.extraDestinations.clear();
	for (const QString &line : destinations_->toPlainText().split('\n', Qt::SkipEmptyParts))
		if (!line.trimmed().isEmpty())
			s.extraDestinations.push_back(line.trimmed().toStdString());
	s.gatePolicy = gatePolicy_->currentData().toInt();
	s.failSafe = failSafe_->currentData().toInt();
	s.maxHoldSeconds = maxHold_->value();
	s.refillMode = refillMode_->currentData().toInt();
	s.refillChunkMs = refillChunk_->value();
	s.refillIntervalSec = refillInterval_->value();
	s.ramLimitMB = ramLimit_->value();
	s.spillDir = spillDir_->text().trimmed().toStdString();
	s.maxBufferMB = maxBuffer_->value();
	s.overflowPolicy = overflow_->currentData().toInt();
	const QString rules = rules_->toPlainText();
	s.rulesText = rules == QString::fromUtf8(kRulesTemplate) ? std::string() : rules.toStdString();
	s.asrEnabled = asrEnabled_->isChecked();
	s.asrModelPath = asrModel_->text().trimmed().toStdString();
	s.asrLanguage = asrLanguage_->currentData().toString().toStdString();
	s.asrThreads = asrThreads_->value();
	c.setSettings(s);
	QDialog::accept();
}

} // namespace sg
