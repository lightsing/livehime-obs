#pragma once

#include <QDialog>
#include <QImage>
#include <QRectF>
#include <QString>

class QLabel;
class QLineEdit;
class QPushButton;

namespace livehime {
class VideoLinkSession;
class VideoLinkCanvas;

class VideoLinkWindow : public QDialog {
    Q_OBJECT
public:
    explicit VideoLinkWindow(VideoLinkSession *session, QWidget *parent);

    // Normalized to the Program frame (0..1). Null/invalid until the user
    // makes an explicit selection or chooses the full frame.
    QRectF selectedCrop() const;

    void setTransportStatus(bool available, const QString &reason);
    // A null image means no preview is available. Ignored while the window is hidden.
    void setProgramPreview(const QImage &image);
    // A local preview failure (for example unsupported HDR). Distinct from an unavailable
    // backend; cleared by a successful preview or a new room/account context.
    void setPreviewError(const QString &reason);

signals:
    // Emitted only after the user explicitly picks a directory.
    void runtimeDirectorySelected(const QString &directory);
    void cropChanged(QRectF crop);
    // Emitted when the window opens and on explicit refresh; stop supplying
    // frames while the window is hidden.
    void previewRequested();

protected:
    // Overridable so tests need no native dialog. Returns an empty string if cancelled.
    virtual QString chooseRuntimeDirectory();
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    void onSessionChanged();
    void updateView();
    void clearSelection();
    void onCropEdited();
    bool uidValid(qint64 *uid = nullptr) const;

    VideoLinkSession *session_;
    VideoLinkCanvas *canvas_;
    QLabel *phase_, *message_, *peer_, *invitation_, *transport_, *selection_, *hint_;
    QLabel *uidLabel_;
    QLineEdit *uid_;
    QPushButton *runtime_;
    QPushButton *refresh_, *full_, *clear_, *invite_, *accept_, *reject_, *cancel_, *leave_, *close_;
    QRectF lastCrop_;
    quint64 context_ = 0;
    bool contextKnown_ = false;
    bool transportAvailable_ = false;
    QString transportReason_;
};
} // namespace livehime
