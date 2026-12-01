#ifndef SETTINGSDIALOG_H
#define SETTINGSDIALOG_H

#include <QDialog>
#include <QVector>

class QTabWidget;
class QLineEdit;
class QComboBox;
class QPlainTextEdit;
class QLabel;
class QSpinBox;
class QDoubleSpinBox;
class QCheckBox;

class SettingsDialog : public QDialog {
    Q_OBJECT
public:
    SettingsDialog(QWidget* parent = nullptr);
    QString getDownloadPath() const;
    static void updateStartupRegistry(bool enabled);

private slots:
    void onSave();
    void onUpdateYtDlp();
    void onUpdateFfmpeg();
    void onUpdateAria2c();
    void onCheckForUpdates();
    void onUpdateReady(const QString& version);
    void onUpdateDownloaded();
    void onUpdateMessage(const QString& error);
    void onRegisterDefaultHandler();
    void onUnregisterDefaultHandler();
    void onBrowseDownloadPath();
    void accept() override;

private:
    QTabWidget* tabWidget;
    QLineEdit* downloadPathEdit;
    QComboBox* chunkCombo;
    QCheckBox* formatFilterEnabledCheck;
    QPlainTextEdit* includeExtensionsEdit;
    QPlainTextEdit* excludeExtensionsEdit;
    QCheckBox* captureMinSizeCheck;
    QDoubleSpinBox* captureMinSizeSpin;
    QCheckBox* skipWebPagesCheck;
    QLabel* ytdlpVersionLabel;
    QLabel* ffmpegVersionLabel;
    QLabel* aria2cVersionLabel;
    QLabel* handlerStatusLabel;
    QSpinBox* speedLimitSpin;
    QSpinBox* maxConcurrentSpin;
    QSpinBox* maxYtDlpJobsSpin;
    QSpinBox* ytDlpFragmentsSpin;
    QSpinBox* maxRetriesSpin;
    QCheckBox* autoOpenInfoCheck;
    QCheckBox* showWindowOnDownloadCheck;
    QCheckBox* notifyDownloadCompleteCheck;
    QCheckBox* clipboardMonitorCheck;
    QComboBox* seedTimeCombo;
    QComboBox* languageCombo;
    QLineEdit* userAgentEdit;
    QPlainTextEdit* headersEdit;
};

#endif
