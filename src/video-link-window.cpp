#include "video-link-window.hpp"

#include "video-link-session.hpp"
#include "video-link-friends.hpp"
#include "video-link-capture-format.hpp"

#include <QFocusEvent>
#include <QComboBox>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QShowEvent>
#include <QStringList>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <functional>
#include <numeric>

namespace livehime {
namespace {
constexpr double DragThreshold = 3.0;

QLabel *label(QWidget *parent)
{
    auto *text = new QLabel(parent);
    text->setTextFormat(Qt::PlainText);
    text->setWordWrap(true);
    return text;
}

bool validCrop(const QRectF &r)
{
    return r.isValid() && r.left() >= 0.0 && r.top() >= 0.0 && r.right() <= 1.0 + 1e-9 && r.bottom() <= 1.0 + 1e-9;
}
} // namespace

class VideoLinkCanvas final : public QWidget {
public:
    explicit VideoLinkCanvas(QWidget *parent) : QWidget(parent)
    {
        setObjectName(QStringLiteral("videoLinkCanvas"));
        setMinimumSize(320, 180);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setFocusPolicy(Qt::StrongFocus);
        setMouseTracking(true);
        setAccessibleName(QStringLiteral("画面截取位置"));
        setToolTip(QStringLiteral("拖动调整画面截取位置；方向键移动1像素，Shift移动10像素；Esc取消拖动"));
    }
    std::function<void()> edited;
    bool hasImage() const
    {
        return !image_.isNull();
    }
    QRectF selection() const
    {
        return committed_;
    }
    QRectF proposal() const
    {
        return committed_.isValid() ? committed_ : nativeSelection(position_, positioned_);
    }
    QSize sourceSize() const
    {
        return pixels_;
    }
    QSize ratio() const
    {
        return explicitRatio_.isValid() ? explicitRatio_ : VideoLinkCaptureFormat::initialSize(pixels_);
    }
    // Largest correctly proportioned subset of an already authorized area.
    QRectF fit(const QRectF &bounds) const
    {
        if (!bounds.isValid() || !pixels_.isValid())
            return {};
        const QSize r = ratio();
        const double scale = std::min(bounds.width() * pixels_.width() / r.width(),
                                      bounds.height() * pixels_.height() / r.height());
        const QSizeF size(scale * r.width() / pixels_.width(), scale * r.height() / pixels_.height());
        if (size.width() * pixels_.width() < 1 || size.height() * pixels_.height() < 1)
            return {};
        return QRectF(bounds.center() - QPointF(size.width() / 2, size.height() / 2), size);
    }
    QRectF nativeSelection(QPointF position = {}, bool positioned = false) const
    {
        if (!pixels_.isValid())
            return {};
        const QSize r = ratio();
        // Native fixed frame fills the limiting Program axis. Integer division
        // and integer centering match interaction_center_crop_window.cc.
        int width = pixels_.width(), height = pixels_.height();
        if (qint64(height) * r.width() <= qint64(width) * r.height())
            width = int(qint64(height) * r.width() / r.height());
        else
            height = int(qint64(width) * r.height() / r.width());
        if (width <= 0 || height <= 0)
            return {};
        const double x = positioned ? std::clamp(position.x() * pixels_.width(), 0.0, double(pixels_.width() - width))
                                    : (pixels_.width() - width) / 2;
        const double y = positioned ? std::clamp(position.y() * pixels_.height(), 0.0, double(pixels_.height() - height))
                                    : (pixels_.height() - height) / 2;
        return fromPx(QRectF(x, y, width, height));
    }
    QRectF approvedCandidate() const
    {
        return nativeSelection(confirmedPosition_, confirmedPositioned_);
    }
    bool setRatio(QSize ratio)
    {
        if (ratio.width() <= 0 || ratio.height() <= 0)
            return false; // Absent RTC updates preserve the current frame and draft.
        const QSize previous = this->ratio();
        explicitRatio_ = ratio;
        const QSize next = this->ratio();
        if (qint64(previous.width()) * next.height() == qint64(previous.height()) * next.width())
            return false;
        cancelDrag();
        committed_ = nativeSelection(position_, positioned_);
        update();
        return true;
    }
    void approvePosition()
    {
        confirmedPosition_ = position_;
        confirmedPositioned_ = positioned_;
    }
    void cancelEdits()
    {
        cancelDrag();
        position_ = confirmedPosition_;
        positioned_ = confirmedPositioned_;
        committed_ = nativeSelection(position_, positioned_);
        update();
    }
    bool setImage(const QImage &image)
    {
        bool discarded = false;
        if (!image.isNull()) {
            bool widthOk = false, heightOk = false;
            const int width = image.text(QStringLiteral("livehime.program.width")).toInt(&widthOk);
            const int height = image.text(QStringLiteral("livehime.program.height")).toInt(&heightOk);
            const QSize next = widthOk && heightOk && width > 0 && height > 0 ? QSize(width, height) : image.size();
            if (pixels_.isValid() &&
                std::abs(double(next.width()) / next.height() - double(pixels_.width()) / pixels_.height()) > 0.001) {
                committed_ = {};
                discarded = true;
                cancelDrag();
            }
            pixels_ = next;
            if (committed_.isValid())
                committed_ = nativeSelection(position_, positioned_);
            error_.clear();
        } else
            cancelDrag();
        image_ = image;
        update();
        return discarded;
    }
    void setError(const QString &error)
    {
        error_ = error;
        if (!error.isEmpty())
            setImage({});
        update();
    }
    void reset()
    {
        cancelDrag();
        committed_ = {};
        image_ = {};
        pixels_ = {};
        explicitRatio_ = {};
        position_ = confirmedPosition_ = {};
        positioned_ = confirmedPositioned_ = false;
        error_.clear();
        update();
    }
    void setSelection(QRectF selection)
    {
        cancelDrag();
        committed_ = selection;
        if (!selection.isValid()) {
            position_ = confirmedPosition_ = {};
            positioned_ = confirmedPositioned_ = false;
        }
        update();
    }
    void selectFull()
    {
        positioned_ = false;
        position_ = {};
        commit(nativeSelection());
        positioned_ = false;
    }
    void clear()
    {
        cancelDrag();
        committed_ = {};
        position_ = confirmedPosition_ = {};
        positioned_ = confirmedPositioned_ = false;
        update();
        if (edited)
            edited();
    }
    void cancelDrag()
    {
        mode_ = None;
        draft_ = {};
        moved_ = false;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        p.fillRect(rect(), QColor("#17191b"));
        if (image_.isNull()) {
            p.setPen(QColor("#a2a7ae"));
            p.drawText(rect().adjusted(24, 24, -24, -24), Qt::AlignCenter | Qt::TextWordWrap,
                       error_.isEmpty() ? QStringLiteral("节目画面载入中…") : error_);
            return;
        }
        const QRectF frame = frameRect();
        p.drawImage(frame, image_);
        const QRectF shown =
            mode_ != None && draft_.isValid() ? draft_ : (proposal());
        if (!shown.isValid())
            return;
        const QRectF selected = toWidget(shown);
        QPainterPath shade;
        shade.setFillRule(Qt::OddEvenFill);
        shade.addRect(frame);
        shade.addRect(selected);
        p.fillPath(shade, QColor(0, 0, 0, 145));
        p.setPen(QPen(QColor("#00aeec"), 2));
        p.setBrush(Qt::NoBrush);
        p.drawRect(selected);
        if (hasFocus()) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(QColor("#00aeec"), 1));
            p.drawRect(rect().adjusted(1, 1, -1, -1));
        }
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        if (image_.isNull() || e->button() != Qt::LeftButton) {
            QWidget::mousePressEvent(e);
            return;
        }
        setFocus(Qt::MouseFocusReason);
        cancelDrag();
        press_ = normalized(e->position());
        pressWidget_ = e->position();
        const QRectF shown = proposal();
        origin_ = toPx(shown);
        if (!toWidget(shown).contains(e->position())) {
            e->ignore();
            return;
        }
        mode_ = Move;
        e->accept();
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (image_.isNull())
            return;
        if (mode_ == None) {
            updateCursor(e->position());
            return;
        }
        const QPointF delta = e->position() - pressWidget_;
        if (!moved_ && std::abs(delta.x()) < DragThreshold && std::abs(delta.y()) < DragThreshold)
            return;
        moved_ = true;
        const QPointF now = normalized(e->position());
        const double w = pixels_.width(), h = pixels_.height();
        QRectF next = origin_;
        next.moveTo(std::clamp(origin_.x() + (now.x() - press_.x()) * w, 0.0, w - origin_.width()),
                    std::clamp(origin_.y() + (now.y() - press_.y()) * h, 0.0, h - origin_.height()));
        if (next.width() > 0 && next.height() > 0)
            draft_ = fromPx(next);
        update();
        e->accept();
    }
    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (mode_ == None || e->button() != Qt::LeftButton) {
            QWidget::mouseReleaseEvent(e);
            return;
        }
        const QRectF result = draft_;
        const bool apply = moved_ && result.isValid();
        cancelDrag();
        if (apply)
            commit(result);
        updateCursor(e->position());
        e->accept();
    }
    void keyPressEvent(QKeyEvent *e) override
    {
        if (image_.isNull()) {
            QWidget::keyPressEvent(e);
            return;
        }
        if (e->key() == Qt::Key_Escape && mode_ != None) {
            cancelDrag();
            e->accept();
            return;
        }
        if (e->key() == Qt::Key_Delete || e->key() == Qt::Key_Backspace) {
            clear();
            e->accept();
            return;
        }
        if (e->key() == Qt::Key_A && e->modifiers().testFlag(Qt::ControlModifier)) {
            selectFull();
            e->accept();
            return;
        }
        double dx = 0, dy = 0;
        const int step = e->modifiers().testFlag(Qt::ShiftModifier) ? 10 : 1;
        if (e->key() == Qt::Key_Left)
            dx = -step;
        else if (e->key() == Qt::Key_Right)
            dx = step;
        else if (e->key() == Qt::Key_Up)
            dy = -step;
        else if (e->key() == Qt::Key_Down)
            dy = step;
        else {
            QWidget::keyPressEvent(e);
            return;
        }
        cancelDrag();
        QRectF next = toPx(proposal());
        if (!next.isValid()) {
            e->accept();
            return;
        }
        next.moveTo(std::clamp(next.x() + dx, 0.0, double(pixels_.width()) - next.width()),
                    std::clamp(next.y() + dy, 0.0, double(pixels_.height()) - next.height()));
        commit(fromPx(next));
        e->accept();
    }
    void focusOutEvent(QFocusEvent *e) override
    {
        cancelDrag();
        QWidget::focusOutEvent(e);
    }

private:
    enum Mode { None, Move };
    QRectF toPx(const QRectF &n) const
    {
        return QRectF(n.x() * pixels_.width(), n.y() * pixels_.height(), n.width() * pixels_.width(),
                      n.height() * pixels_.height());
    }
    QRectF fromPx(const QRectF &r) const
    {
        return QRectF(r.x() / pixels_.width(), r.y() / pixels_.height(), r.width() / pixels_.width(),
                      r.height() / pixels_.height());
    }
    QRectF frameRect() const
    {
        const QRectF avail = QRectF(rect()).adjusted(12, 12, -12, -12);
        if (!pixels_.isValid())
            return avail;
        const double scale = std::min(avail.width() / pixels_.width(), avail.height() / pixels_.height());
        const QSizeF size(pixels_.width() * scale, pixels_.height() * scale);
        return QRectF(avail.center() - QPointF(size.width() / 2, size.height() / 2), size);
    }
    QRectF toWidget(const QRectF &n) const
    {
        const auto f = frameRect();
        return QRectF(f.x() + n.x() * f.width(), f.y() + n.y() * f.height(), n.width() * f.width(),
                      n.height() * f.height());
    }
    QPointF normalized(QPointF p) const
    {
        const auto f = frameRect();
        return QPointF(std::clamp((p.x() - f.x()) / std::max(1.0, f.width()), 0.0, 1.0),
                       std::clamp((p.y() - f.y()) / std::max(1.0, f.height()), 0.0, 1.0));
    }
    void updateCursor(QPointF p)
    {
        const auto selected = toWidget(proposal());
        setCursor(selected.contains(p) ? Qt::SizeAllCursor : Qt::ArrowCursor);
    }
    void commit(QRectF crop)
    {
        if (crop == committed_)
            return;
        committed_ = crop;
        if (crop.isValid()) {
            position_ = crop.topLeft();
            positioned_ = true;
        }
        update();
        if (edited)
            edited();
    }
    QImage image_;
    QSize pixels_, explicitRatio_;
    QString error_;
    QRectF committed_, draft_, origin_;
    QPointF press_, pressWidget_;
    Mode mode_ = None;
    QPointF position_, confirmedPosition_;
    bool positioned_ = false, confirmedPositioned_ = false;
    bool moved_ = false;
};

VideoLinkWindow::VideoLinkWindow(VideoLinkSession *session, QWidget *parent)
    : QDialog(parent, Qt::Window | Qt::WindowTitleHint | Qt::WindowSystemMenuHint | Qt::WindowMinMaxButtonsHint |
                          Qt::WindowCloseButtonHint),
      session_(session)
{
    setObjectName(QStringLiteral("videoLinkWindow"));
    setWindowTitle(QStringLiteral("视频连线"));
    setAttribute(Qt::WA_QuitOnClose, false);
    setSizeGripEnabled(true);
    setMinimumSize(480, 420);
    resize(760, 670);
    setStyleSheet(QStringLiteral(
        "QDialog#videoLinkWindow, QDialog#videoLinkWindow * { font-family: 'Microsoft YaHei UI'; }"
        "QDialog#videoLinkWindow { background: #242628; color: #f1f2f3; }"
        "QLabel { color: #c8cbd0; font-size: 13px; }"
        "QLabel#videoLinkPhase { color: #ffffff; font-size: 18px; font-weight: 600; }"
        "QLabel#videoLinkSelection, QLabel#videoLinkTransport { color: #a2a7ae; font-size: 12px; }"
        "QPushButton { min-height: 30px; padding: 0 18px; border: 1px solid #50545a; border-radius: 4px; background: "
        "#34373b; color: #e6e8eb; }"
        "QPushButton:hover { background: #454950; }"
        "QPushButton:disabled { color: #777c84; border-color: #3b3e43; background: #2c2f32; }"
        "QPushButton#videoLinkCropConfirm, QPushButton#videoLinkInvite, QPushButton#videoLinkAccept { background: "
        "#00aeec; border-color: #00aeec; color: white; }"
        "QPushButton#videoLinkCropConfirm:disabled, QPushButton#videoLinkInvite:disabled, "
        "QPushButton#videoLinkAccept:disabled { background: #33434b; border-color: #33434b; color: #7c8990; }"
        "QLineEdit, QComboBox { min-height: 32px; padding: 0 10px; background: #17191b; border: 1px solid #50545a; border-radius: "
        "4px; color: #f1f2f3; }"
        "QLineEdit:focus { border-color: #00aeec; }"
        "QComboBox QAbstractItemView { background: #17191b; color: #f1f2f3; selection-background-color: #174b5e; }"
        "QListWidget { background: #17191b; color: #e6e8eb; border: 1px solid #50545a; border-radius: 4px; }"
        "QListWidget::item { padding: 10px; } QListWidget::item:selected { background: #174b5e; }"
        "QListWidget::item:disabled { color: #8a8f97; }"));

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(22, 18, 22, 18);
    layout->setSpacing(12);

    phase_ = label(this);
    phase_->setObjectName(QStringLiteral("videoLinkPhase"));
    auto font = phase_->font();
    font.setBold(true);
    phase_->setFont(font);
    layout->addWidget(phase_);
    auto *intro = label(this);
    intro->setText(QStringLiteral("视频连线是主播之间进行实时视频互动的工具，你可以邀请你的好友主播进行连线哦"));
    layout->addWidget(intro);
    message_ = label(this);
    message_->setObjectName(QStringLiteral("videoLinkMessage"));
    layout->addWidget(message_);
    peer_ = label(this);
    peer_->setObjectName(QStringLiteral("videoLinkPeer"));
    layout->addWidget(peer_);
    invitation_ = label(this);
    invitation_->setObjectName(QStringLiteral("videoLinkInvitation"));
    layout->addWidget(invitation_);
    transport_ = label(this);
    transport_->setObjectName(QStringLiteral("videoLinkTransport"));
    layout->addWidget(transport_);
    runtime_ = new QPushButton(QStringLiteral("重试准备视频组件"), this);
    runtime_->setObjectName(QStringLiteral("videoLinkRuntime"));
    runtime_->setAutoDefault(false);
    runtime_->setToolTip(QStringLiteral("自动下载并检查视频连线所需组件"));
    auto *runtimeRow = new QHBoxLayout;
    runtimeRow->addWidget(runtime_);
    runtimeRow->addStretch();
    layout->addLayout(runtimeRow);

    canvas_ = new VideoLinkCanvas(this);
    auto *cropTitle = label(this);
    cropTitle->setText(QStringLiteral("拖动调整画面截取位置"));
    cropTitle->setStyleSheet(QStringLiteral("color: #00aeec; font-size: 14px;"));
    layout->addWidget(cropTitle);
    layout->addWidget(canvas_, 1);

    auto *tools = new QHBoxLayout;
    selection_ = label(this);
    selection_->setObjectName(QStringLiteral("videoLinkSelection"));
    refresh_ = new QPushButton(QStringLiteral("刷新预览"), this);
    refresh_->setObjectName(QStringLiteral("videoLinkRefresh"));
    full_ = new QPushButton(QStringLiteral("重置位置"), this);
    full_->setObjectName(QStringLiteral("videoLinkFull"));
    clear_ = new QPushButton(QStringLiteral("清除"), this);
    clear_->setObjectName(QStringLiteral("videoLinkClear"));
    tools->addWidget(selection_, 1);
    for (auto *b : {refresh_, full_, clear_}) {
        b->setAutoDefault(false);
        tools->addWidget(b);
    }
    layout->addLayout(tools);
    auto *cropActions = new QHBoxLayout;
    auto *cropNote = label(this);
    cropNote->setText(QStringLiteral("截取画面仅分享给对方；点击确定后生效"));
    cropActions->addWidget(cropNote, 1);
    cropCancel_ = new QPushButton(QStringLiteral("取消"), this);
    cropCancel_->setObjectName(QStringLiteral("videoLinkCropCancel"));
    cropConfirm_ = new QPushButton(QStringLiteral("确定"), this);
    cropConfirm_->setObjectName(QStringLiteral("videoLinkCropConfirm"));
    cropCancel_->setAutoDefault(false);
    cropConfirm_->setAutoDefault(false);
    cropActions->addWidget(cropCancel_);
    cropActions->addWidget(cropConfirm_);
    layout->addLayout(cropActions);

    auto *microphoneRow = new QHBoxLayout;
    auto *microphoneLabel = new QLabel(QStringLiteral("连线麦克风"), this);
    microphoneLabel->setTextFormat(Qt::PlainText);
    microphone_ = new QComboBox(this);
    microphone_->setObjectName(QStringLiteral("videoLinkMicrophone"));
    microphone_->setAccessibleName(QStringLiteral("连线麦克风"));
    microphone_->setToolTip(QStringLiteral("选择 OBS 中已有的麦克风输入；未选择时不发送麦克风声音"));
    microphoneLabel->setBuddy(microphone_);
    microphoneRow->addWidget(microphoneLabel);
    microphoneRow->addWidget(microphone_, 1);
    layout->addLayout(microphoneRow);
    updateMicrophoneInputs();
    connect(microphone_, &QComboBox::currentIndexChanged, this, [this](int index) {
        if (index < 0) return;
        const auto uuid = microphone_->itemData(index).toString();
        if (microphoneUuid_ == uuid) return;
        microphoneUuid_ = uuid;
        emit microphoneChanged(uuid);
    });

    auto *inviteRow = new QHBoxLayout;
    auto *uidLabel = uidLabel_ = new QLabel(QStringLiteral("对方 UID"), this);
    uidLabel->setTextFormat(Qt::PlainText);
    uid_ = new QLineEdit(this);
    uid_->setObjectName(QStringLiteral("videoLinkUid"));
    uid_->setPlaceholderText(QStringLiteral("对方的 B 站 UID"));
    uid_->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("[0-9]{0,18}")), uid_));
    uid_->setClearButtonEnabled(true);
    uid_->setAccessibleName(QStringLiteral("对方 UID"));
    uidLabel->setBuddy(uid_);
    invite_ = new QPushButton(QStringLiteral("邀请主播连线"), this);
    invite_->setObjectName(QStringLiteral("videoLinkInvite"));
    inviteRow->addWidget(uidLabel);
    inviteRow->addWidget(uid_, 1);
    friendOpen_ = new QPushButton(QStringLiteral("好友主播"), this);
    friendOpen_->setObjectName(QStringLiteral("videoLinkFriendsOpen"));
    friendOpen_->setAutoDefault(false);
    inviteRow->addWidget(friendOpen_);
    inviteRow->addWidget(invite_);
    layout->addLayout(inviteRow);

    friendsPanel_ = new QWidget(this);
    friendsPanel_->setObjectName(QStringLiteral("videoLinkFriendsPanel"));
    auto *friendsLayout = new QVBoxLayout(friendsPanel_);
    friendsLayout->setContentsMargins(0, 0, 0, 0);
    friendList_ = new QListWidget(friendsPanel_);
    friendList_->setObjectName(QStringLiteral("videoLinkFriendsList"));
    friendList_->setMinimumHeight(100);
    friendList_->setMaximumHeight(180);
    friendList_->setSelectionMode(QAbstractItemView::SingleSelection);
    friendsLayout->addWidget(friendList_);
    auto *friendActions = new QHBoxLayout;
    friendStatus_ = label(friendsPanel_);
    friendStatus_->setObjectName(QStringLiteral("videoLinkFriendsStatus"));
    friendActions->addWidget(friendStatus_, 1);
    friendRefresh_ = new QPushButton(QStringLiteral("刷新"), friendsPanel_);
    friendRefresh_->setObjectName(QStringLiteral("videoLinkFriendsRefresh"));
    friendMore_ = new QPushButton(QStringLiteral("加载更多"), friendsPanel_);
    friendMore_->setObjectName(QStringLiteral("videoLinkFriendsMore"));
    friendUse_ = new QPushButton(QStringLiteral("选用此主播"), friendsPanel_);
    friendUse_->setObjectName(QStringLiteral("videoLinkFriendsUse"));
    for (auto *button : {friendRefresh_, friendMore_, friendUse_}) { button->setAutoDefault(false); friendActions->addWidget(button); }
    friendsLayout->addLayout(friendActions);
    layout->addWidget(friendsPanel_);
    friendsPanel_->hide();

    hint_ = label(this);
    hint_->setObjectName(QStringLiteral("videoLinkHint"));
    layout->addWidget(hint_);

    auto *actions = new QHBoxLayout;
    accept_ = new QPushButton(QStringLiteral("接受"), this);
    accept_->setObjectName(QStringLiteral("videoLinkAccept"));
    reject_ = new QPushButton(QStringLiteral("拒绝"), this);
    reject_->setObjectName(QStringLiteral("videoLinkReject"));
    cancel_ = new QPushButton(QStringLiteral("取消邀请"), this);
    cancel_->setObjectName(QStringLiteral("videoLinkCancel"));
    leave_ = new QPushButton(QStringLiteral("结束连线"), this);
    leave_->setObjectName(QStringLiteral("videoLinkLeave"));
    close_ = new QPushButton(QStringLiteral("关闭窗口"), this);
    close_->setObjectName(QStringLiteral("videoLinkClose"));
    close_->setToolTip(QStringLiteral("关闭窗口不会结束已建立的连线"));
    for (auto *b : {invite_, accept_, reject_, cancel_, leave_, close_})
        b->setAutoDefault(false);
    actions->addWidget(accept_);
    actions->addWidget(reject_);
    actions->addWidget(cancel_);
    actions->addWidget(leave_);
    actions->addStretch();
    actions->addWidget(close_);
    layout->addLayout(actions);

    canvas_->edited = [this] { onCropEdited(); };
    connect(refresh_, &QPushButton::clicked, this, &VideoLinkWindow::previewRequested);
    connect(full_, &QPushButton::clicked, this, [this] {
        if (!canvas_->hasImage())
            return;
        canvas_->selectFull();
        canvas_->setFocus();
    });
    connect(clear_, &QPushButton::clicked, this, [this] { clearSelection(); });
    connect(cropCancel_, &QPushButton::clicked, this, [this] {
        canvas_->cancelEdits();
        updateView();
    });
    connect(cropConfirm_, &QPushButton::clicked, this, [this] {
        if (!canvas_->hasImage() || !cropConfirm_->isEnabled())
            return;
        if (!canvas_->selection().isValid())
            canvas_->selectFull();
        acceptedCrop_ = authorizedCrop_ = canvas_->selection();
        canvas_->approvePosition();
        if (acceptedCrop_ != lastCrop_) {
            lastCrop_ = acceptedCrop_;
            emit cropChanged(acceptedCrop_);
        }
        updateView();
    });
    connect(uid_, &QLineEdit::textChanged, this, [this] { updateView(); });
    connect(uid_, &QLineEdit::textEdited, this, [this] { selectedFriendUid_ = 0; selectedFriendName_.clear(); updateView(); });
    connect(friendOpen_, &QPushButton::clicked, this, [this] {
        if (!friends_ || !friends_->allowed() || (session_ && session_->busy())) return;
        friendsPanel_->show(); friends_->refresh();
    });
    connect(friendRefresh_, &QPushButton::clicked, this, [this] { if (friends_ && (!session_ || !session_->busy())) friends_->refresh(); });
    connect(friendMore_, &QPushButton::clicked, this, [this] { if (friends_ && (!session_ || !session_->busy())) friends_->more(); });
    connect(friendList_, &QListWidget::itemSelectionChanged, this, [this] { updateView(); });
    connect(friendUse_, &QPushButton::clicked, this, [this] {
        auto *item = friendList_->currentItem();
        const auto id = item ? item->data(Qt::UserRole).toLongLong() : 0;
        if (!friends_ || !friends_->canSelect(id) || (session_ && session_->busy())) return;
        // Selection is deliberately not an invitation. The existing explicit
        // Invite action and its account/room/crop checks remain authoritative.
        selectedFriendUid_ = id; selectedFriendName_ = item->data(Qt::UserRole + 1).toString();
        uid_->setText(QString::number(id));
        uid_->setToolTip(item->data(Qt::UserRole + 1).toString());
        friendsPanel_->hide();
    });
    connect(uid_, &QLineEdit::returnPressed, invite_, &QPushButton::click);
    connect(runtime_, &QPushButton::clicked, this, [this] {
        const auto phase = session_ ? session_->phase() : VideoLinkSession::Phase::Idle;
        if (session_ && (phase == VideoLinkSession::Phase::Idle || phase == VideoLinkSession::Phase::Ended ||
                         (phase == VideoLinkSession::Phase::Incoming && session_->canReject())))
            emit runtimeSetupRequested();
    });
    connect(close_, &QPushButton::clicked, this, &QWidget::close);
    connect(invite_, &QPushButton::clicked, this, [this] {
        qint64 uid = 0;
        if (session_ && session_->canInvite() && transportAvailable_ && validCrop(selectedCrop()) &&
            canvas_->hasImage() && uidValid(&uid))
            session_->invite(uid);
    });
    connect(accept_, &QPushButton::clicked, this, [this] {
        if (session_ && session_->canAccept() && transportAvailable_ && validCrop(selectedCrop()) &&
            canvas_->hasImage())
            session_->accept();
    });
    connect(reject_, &QPushButton::clicked, this, [this] {
        if (session_ && session_->canReject())
            session_->reject();
    });
    connect(cancel_, &QPushButton::clicked, this, [this] {
        if (session_ && session_->canCancel())
            session_->cancel();
    });
    connect(leave_, &QPushButton::clicked, this, [this] {
        if (session_ && session_->canLeave())
            session_->leave();
    });
    if (session_) {
        connect(session_, &VideoLinkSession::changed, this, &VideoLinkWindow::onSessionChanged);
        context_ = static_cast<quint64>(session_->contextVersion());
        contextKnown_ = true;
    }
    setTransportStatus(false, QString());
    updateView();
}

QRectF VideoLinkWindow::selectedCrop() const
{
    const QRectF r = acceptedCrop_;
    return validCrop(r) ? r : QRectF();
}

QSize VideoLinkWindow::programSize() const
{
    return canvas_->sourceSize();
}

void VideoLinkWindow::setMicrophoneInputs(const QVector<QPair<QString, QString>> &inputs)
{
    if (microphoneInputs_ == inputs) return;
    microphoneInputs_ = inputs;
    updateMicrophoneInputs();
}
void VideoLinkWindow::setSelectedMicrophoneUuid(const QString &uuid)
{
    microphoneUuid_ = uuid;
    updateMicrophoneInputs();
}
QString VideoLinkWindow::selectedMicrophoneUuid() const { return microphoneUuid_; }
void VideoLinkWindow::updateMicrophoneInputs()
{
    const QSignalBlocker blocked(microphone_);
    microphone_->clear();
    microphone_->addItem(QStringLiteral("不发送麦克风"), QString{});
    for (const auto &input : microphoneInputs_) {
        if (!input.first.isEmpty()) microphone_->addItem(input.second, input.first);
    }
    auto selected = microphone_->findData(microphoneUuid_);
    if (selected < 0) {
        microphone_->addItem(QStringLiteral("已移除的麦克风（未发送）"), microphoneUuid_);
        selected = microphone_->count() - 1;
        if (auto *model = qobject_cast<QStandardItemModel *>(microphone_->model()))
            if (auto *item = model->item(selected)) item->setFlags(Qt::NoItemFlags);
    }
    microphone_->setCurrentIndex(selected);
}
void VideoLinkWindow::setFriendsModel(VideoLinkFriends *friends)
{
    if (friends_) disconnect(friends_, nullptr, this, nullptr);
    friends_ = friends;
    if (friends_) connect(friends_, &VideoLinkFriends::changed, this, [this] { updateFriendsView(); updateView(); });
    updateFriendsView(); updateView();
}
void VideoLinkWindow::updateFriendsView()
{
    const auto *current = friendList_->currentItem();
    const auto selected = current ? current->data(Qt::UserRole).toLongLong() : 0;
    const QSignalBlocker block(friendList_);
    friendList_->clear();
    if (friends_) for (const auto &entry : friends_->entries()) {
        auto *item = new QListWidgetItem(QStringLiteral("%1    UID %2%3").arg(entry.name).arg(entry.uid)
            .arg(entry.reason.isEmpty() ? QString() : QStringLiteral("\n%1").arg(entry.reason)), friendList_);
        item->setData(Qt::UserRole, entry.uid); item->setData(Qt::UserRole + 1, entry.name);
        if (!entry.reason.isEmpty()) item->setFlags(item->flags() & ~Qt::ItemIsEnabled & ~Qt::ItemIsSelectable);
        if (entry.uid == selected) friendList_->setCurrentItem(item);
    }
    friendStatus_->setText(friends_ ? friends_->message() : QStringLiteral("请在当前账号的直播间开播后选择好友主播。"));
}

void VideoLinkWindow::setCaptureAspectRatio(QSize pixelRatio)
{
    if (!canvas_->setRatio(pixelRatio)) { updateView(); return; }
    if (authorizedCrop_.isValid()) {
        const auto candidate = canvas_->approvedCandidate();
        const auto consent = authorizedCrop_.adjusted(-1e-9, -1e-9, 1e-9, 1e-9);
        // Keep the last explicit consent independent of temporary renegotiation
        // subsets, so A -> B -> A cannot cumulatively shrink the shared area.
        const auto overlap = authorizedCrop_.intersected(candidate);
        acceptedCrop_ = consent.contains(candidate) ? candidate
                         : canvas_->fit(overlap.isValid() ? overlap : authorizedCrop_);
        if (acceptedCrop_ != lastCrop_) {
            lastCrop_ = acceptedCrop_;
            emit cropChanged(acceptedCrop_);
        }
    }
    updateView();
}

void VideoLinkWindow::setTransportStatus(bool available, const QString &reason)
{
    transportAvailable_ = available;
    transportReason_ = reason.trimmed();
    updateView();
}

void VideoLinkWindow::setRuntimeDetails(const QString &text)
{
    runtimeDetails_ = text.trimmed();
    updateView();
}

void VideoLinkWindow::setProgramPreview(const QImage &image)
{
    if (!isVisible())
        return;
    const bool discarded = canvas_->setImage(image);
    if (discarded)
        clearSelection();
    else
        updateView();
}

void VideoLinkWindow::setPreviewError(const QString &reason)
{
    canvas_->setError(reason.trimmed());
    updateView();
}

void VideoLinkWindow::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    updateView();
    emit previewRequested();
}

void VideoLinkWindow::hideEvent(QHideEvent *event)
{
    // Drop the frame so the preview producer has no reason to keep running.
    canvas_->setImage(QImage());
    updateView();
    QDialog::hideEvent(event);
}

void VideoLinkWindow::onSessionChanged()
{
    const quint64 version = session_ ? static_cast<quint64>(session_->contextVersion()) : 0;
    if (contextKnown_ && version != context_) {
        // Room or account changed: the old selection and preview belong to another context.
        context_ = version;
        uid_->clear();
        selectedFriendUid_ = 0; selectedFriendName_.clear();
        canvas_->reset();
        clearSelection();
        if (isVisible())
            emit previewRequested();
        return;
    }
    updateView();
}

void VideoLinkWindow::onCropEdited()
{
    // Editing is a draft until the explicit native-style “确定” action.
    // Delete is an explicit withdrawal and must stop active sharing immediately.
    if (!canvas_->selection().isValid() && acceptedCrop_.isValid())
        clearSelection();
    updateView();
}

void VideoLinkWindow::clearSelection()
{
    acceptedCrop_ = authorizedCrop_ = {};
    canvas_->setSelection({});
    if (lastCrop_.isValid()) {
        lastCrop_ = {};
        emit cropChanged({});
    }
    updateView();
}

bool VideoLinkWindow::uidValid(qint64 *uid) const
{
    bool ok = false;
    const qint64 value = uid_->text().toLongLong(&ok);
    if (uid && ok)
        *uid = value;
    return ok && value > 0;
}

void VideoLinkWindow::updateView()
{
    const bool s = session_ != nullptr;
    phase_->setText(s ? session_->phaseLabel() : QStringLiteral("视频连线不可用"));
    const QString msg = s ? session_->message() : QString();
    message_->setText(msg);
    message_->setVisible(!msg.isEmpty());
    using Phase = VideoLinkSession::Phase;
    const Phase phase = s ? session_->phase() : Phase::Idle;
    const bool entry = !s || phase == Phase::Idle || phase == Phase::Ended;
    const bool incoming = s && phase == Phase::Incoming;
    const bool waiting = s && (phase == Phase::Outgoing || phase == Phase::WaitingJoin);
    const bool active = s && (phase == Phase::Joining || phase == Phase::Connected);
    const qint64 peer = s ? static_cast<qint64>(session_->peerUid()) : 0;
    peer_->setText(QStringLiteral("对方 UID：%1").arg(peer));
    peer_->setVisible(peer > 0 && (incoming || waiting || active));
    const QString invitation = incoming ? session_->invitationText() : QString();
    invitation_->setText(invitation);
    invitation_->setVisible(!invitation.isEmpty());
    const bool locate = s && (entry || (incoming && session_->canReject())) && !transportAvailable_;
    QStringList transportText;
    if (transportAvailable_) {
        if (!runtimeDetails_.isEmpty())
            transportText.append(runtimeDetails_);
        if (!transportReason_.isEmpty())
            transportText.append(transportReason_);
    } else
        transportText.append(transportReason_.isEmpty() ? QStringLiteral("正在准备视频连线组件…") : transportReason_);
    transport_->setText(transportText.join('\n'));
    transport_->setVisible(!transportReason_.isEmpty() ||
                           ((!transportAvailable_ || !runtimeDetails_.isEmpty()) && (entry || incoming)));
    runtime_->setVisible(locate);

    const bool image = canvas_->hasImage();
    const QRectF crop = selectedCrop();
    const bool cropOk = !crop.isNull();
    const auto proposed = canvas_->proposal();
    const auto pixels = canvas_->sourceSize();
    const QSize ratio = canvas_->ratio();
    const int divisor = std::gcd(ratio.width(), ratio.height());
    if (image && proposed.isValid()) {
        const QString text =
            QStringLiteral("%1:%2  ·  位置 %3, %4  ·  尺寸 %5 × %6 像素%7")
                .arg(ratio.width() / divisor)
                .arg(ratio.height() / divisor)
                .arg(qRound(proposed.x() * pixels.width()))
                .arg(qRound(proposed.y() * pixels.height()))
                .arg(qRound(proposed.width() * pixels.width()))
                .arg(qRound(proposed.height() * pixels.height()))
                .arg(proposed == acceptedCrop_ ? QStringLiteral("  已确认")
                     : (authorizedCrop_.isValid() ? QStringLiteral("  待确认（当前分享保留已确认范围）")
                                                  : QStringLiteral("  待确认")));
        selection_->setText(text);
        canvas_->setAccessibleDescription(text);
    } else {
        selection_->setText(QStringLiteral("画面截取位置"));
        canvas_->setAccessibleDescription(selection_->text());
    }

    const bool canInvite = s && session_->canInvite();
    const bool canAccept = s && session_->canAccept();
    const bool selectionReady = image && cropOk;
    const bool uidOk = uidValid();
    refresh_->setEnabled(true);
    full_->setEnabled(image);
    clear_->setEnabled(cropOk || canvas_->selection().isValid());
    const bool confirmed = proposed.isValid() && proposed == acceptedCrop_;
    cropConfirm_->setText(confirmed ? QStringLiteral("已确定") : QStringLiteral("确定"));
    cropConfirm_->setEnabled(image && proposed.isValid() && !confirmed);
    cropCancel_->setEnabled(canvas_->selection().isValid() && canvas_->selection() != acceptedCrop_);
    // Phase decides what is shown; the session's can*() flags decide what is enabled.
    uidLabel_->setVisible(entry);
    uid_->setVisible(entry);
    invite_->setVisible(entry);
    friendOpen_->setVisible(entry);
    if (!entry) friendsPanel_->hide();
    friendOpen_->setEnabled(entry && friends_ && friends_->allowed() && !friends_->pending());
    friendRefresh_->setEnabled(entry && friends_ && friends_->allowed() && !friends_->pending());
    friendMore_->setEnabled(entry && friends_ && friends_->hasMore());
    const auto *friendItem = friendList_->currentItem();
    friendUse_->setEnabled(entry && friends_ && friendItem && friends_->canSelect(friendItem->data(Qt::UserRole).toLongLong()));
    uid_->setEnabled(canInvite);
    invite_->setEnabled(canInvite && transportAvailable_ && selectionReady && uidOk);
    accept_->setVisible(incoming);
    reject_->setVisible(incoming);
    accept_->setEnabled(canAccept && transportAvailable_ && selectionReady);
    reject_->setEnabled(s && session_->canReject());
    cancel_->setVisible(waiting);
    cancel_->setEnabled(s && session_->canCancel());
    leave_->setVisible(active || (s && session_->canLeave()));
    leave_->setEnabled(s && session_->canLeave());

    QString hint;
    if ((entry && canInvite) || (incoming && canAccept)) {
        if (!transportAvailable_)
            hint =
                QStringLiteral("服务暂不可用，无法%1").arg(incoming ? QStringLiteral("接受") : QStringLiteral("邀请"));
        else if (!image)
            hint = QStringLiteral("需要先获取节目预览");
        else if (!cropOk)
            hint = QStringLiteral("请调整画面截取位置后点击“确定”");
        else if (entry && !uidOk)
            hint = QStringLiteral("请输入对方 UID");
    }
    if (hint.isEmpty() && entry && selectedFriendUid_ > 0 && uid_->text() == QString::number(selectedFriendUid_))
        hint = QStringLiteral("已选择好友主播：%1。点击“邀请主播连线”发出邀请。").arg(selectedFriendName_);
    hint_->setText(hint);
    hint_->setVisible(!hint.isEmpty());
}
} // namespace livehime
