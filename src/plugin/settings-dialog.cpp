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
#include <QVBoxLayout>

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
	auto *modelRow = new QHBoxLayout;
	asrModel_ = new QLineEdit(QString::fromStdString(s.asrModelPath), kw);
	asrModel_->setPlaceholderText("ggml-base.en.bin");
	auto *browse = new QPushButton(T("StreamGuard.Settings.Browse"), kw);
	modelRow->addWidget(asrModel_, 1);
	modelRow->addWidget(browse);
	af->addRow(T("StreamGuard.Settings.AsrModel"), modelRow);
	asrLanguage_ = new QLineEdit(QString::fromStdString(s.asrLanguage), kw);
	af->addRow(T("StreamGuard.Settings.AsrLanguage"), asrLanguage_);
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
	s.asrLanguage = asrLanguage_->text().trimmed().toStdString();
	s.asrThreads = asrThreads_->value();
	c.setSettings(s);
	QDialog::accept();
}

} // namespace sg
