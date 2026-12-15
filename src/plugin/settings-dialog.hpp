#pragma once

#include "controller.hpp"
#include "model-downloader.hpp"

#include <QDialog>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QTimer;
class QSpinBox;

namespace sg {

// StreamGuard settings: encoding, moderation policies, memory, extra
// destinations, keyword rules and speech recognition.
class SettingsDialog : public QDialog {
	Q_OBJECT

public:
	explicit SettingsDialog(QWidget *parent = nullptr);

private slots:
	void accept() override;
	void browseModel();
	void reject() override;
	void modelPicked();
	void updateModelStatus();
	void downloadModel();
	void pollDownload();
	void browseSpill();
	void checkRules();

private:
	QComboBox *encoder_ = nullptr;
	QSpinBox *videoBitrate_ = nullptr;
	QSpinBox *audioBitrate_ = nullptr;
	QSpinBox *keyint_ = nullptr;
	QSpinBox *panic_ = nullptr;
	QComboBox *gatePolicy_ = nullptr;
	QComboBox *failSafe_ = nullptr;
	QSpinBox *maxHold_ = nullptr;
	QComboBox *refillMode_ = nullptr;
	QSpinBox *refillChunk_ = nullptr;
	QSpinBox *refillInterval_ = nullptr;
	QSpinBox *ramLimit_ = nullptr;
	QLineEdit *spillDir_ = nullptr;
	QSpinBox *maxBuffer_ = nullptr;
	QComboBox *overflow_ = nullptr;
	QPlainTextEdit *destinations_ = nullptr;
	QPlainTextEdit *rules_ = nullptr;
	QLabel *rulesStatus_ = nullptr;
	QCheckBox *asrEnabled_ = nullptr;
	QLineEdit *asrModel_ = nullptr;
	QComboBox *asrModelPick_ = nullptr;
	QComboBox *asrLanguage_ = nullptr;
	QPushButton *downloadButton_ = nullptr;
	QProgressBar *downloadProgress_ = nullptr;
	QLabel *modelStatus_ = nullptr;
	QTimer *downloadTimer_ = nullptr;
	ModelDownloader downloader_;

	static std::string modelsDir();
	void refreshModelList();
	QSpinBox *asrThreads_ = nullptr;
};

} // namespace sg
