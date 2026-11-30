#pragma once

#include <QDialog>
#include <QImage>
#include <QRectF>
#include <QSize>
#include <QPointer>
#include <QString>
#include <QVector>
#include <QPair>

class QLabel;
class QLineEdit;
class QPushButton;
class QListWidget;
class QComboBox;

namespace livehime {
class VideoLinkSession;
class VideoLinkCanvas;
class VideoLinkFriends;

class VideoLinkWindow : public QDialog {
    Q_OBJECT
public:
    explicit VideoLinkWindow(VideoLinkSession *session, QWidget *parent);

    // Normalized to the Program frame (0..1). Null/invalid until the user
    // confirms the proposed fixed-aspect selection.
    QRectF selectedCrop() const;
    QSize programSize() const;
    void setFriendsModel(VideoLinkFriends *friends);
    // Inventory contains existing OBS microphone inputs, identified by UUID.
    // Missing selections stay unavailable; another input is never substituted.
    void setMicrophoneInputs(const QVector<QPair<QString, QString>> &inputs);
    void setSelectedMicrophoneUuid(const QString &uuid);
    QString selectedMicrophoneUuid() const;

    void setTransportStatus(bool available, const QString &reason);
    void setRuntimeDetails(const QString &text);
    // Pixel aspect of the negotiated RTC template, never normalized w/h.
    // Absent updates preserve the current template; native initial sizes apply until supplied.
    void setCaptureAspectRatio(QSize pixelRatio);
    // A null image means no preview is available. Ignored while the window is hidden.
    void setProgramPreview(const QImage &image);
    // A local preview failure (for example unsupported HDR). Distinct from an unavailable
    // backend; cleared by a successful preview or a new room/account context.
    void setPreviewError(const QString &reason);

signals:
    void runtimeSetupRequested();
    void cropChanged(QRectF crop);
    void microphoneChanged(const QString &uuid);
    // Emitted when the window opens and on explicit refresh; stop supplying
    // frames while the window is hidden.
    void previewRequested();

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    void onSessionChanged();
    void updateView();
    void clearSelection();
    void onCropEdited();
    void updateFriendsView();
    void updateMicrophoneInputs();
    bool uidValid(qint64 *uid = nullptr) const;

    VideoLinkSession *session_;
    VideoLinkCanvas *canvas_;
    QLabel *phase_, *message_, *peer_, *invitation_, *transport_, *selection_, *hint_;
    QLabel *uidLabel_;
    QLineEdit *uid_;
    QComboBox *microphone_;
    QVector<QPair<QString, QString>> microphoneInputs_;
    QString microphoneUuid_;
    QPushButton *runtime_;
    QPushButton *refresh_, *full_, *clear_, *invite_, *accept_, *reject_, *cancel_, *leave_, *close_;
    QPushButton *cropConfirm_, *cropCancel_;
    QPointer<VideoLinkFriends> friends_;
    QWidget *friendsPanel_;
    QListWidget *friendList_;
    QLabel *friendStatus_;
    QPushButton *friendOpen_, *friendRefresh_, *friendMore_, *friendUse_;
    QString selectedFriendName_;
    qint64 selectedFriendUid_ = 0;
    QRectF acceptedCrop_;
    QRectF authorizedCrop_;
    QRectF lastCrop_;
    quint64 context_ = 0;
    bool contextKnown_ = false;
    bool transportAvailable_ = false;
    QString transportReason_;
    QString runtimeDetails_;
};
} // namespace livehime
