#include "video-link-window.hpp"

#include "video-link-session.hpp"
#include "video-link-friends.hpp"

#include <QFocusEvent>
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
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <functional>
#include <numeric>

namespace livehime {
namespace {
constexpr double HandleReach = 8.0;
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
        setToolTip(QStringLiteral("拖动调整画面截取位置；拖动边角等比缩放；方向键移动1像素，Shift移动10像素；Ctrl+"
                                  "方向键等比缩放；Esc取消拖动"));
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
    QSize sourceSize() const
    {
        return pixels_;
    }
    // Native 8.15 reads OBS base pixels at RVA 0x3e33f0. Invalid RTC resolution
    // falls back to 1280x720 at 0x3d334e or 720x1280 at 0x3d313c, then centers
    // the fixed pixel-aspect crop independently of the audience template.
    QSize ratio() const
    {
        return explicitRatio_.isValid() ? explicitRatio_
                                        : (pixels_.width() > pixels_.height() ? QSize(16, 9) : QSize(9, 16));
    }
    QRectF fit(const QRectF &bounds) const
    {
        if (!bounds.isValid() || !pixels_.isValid())
            return {};
        const QSize r = ratio();
        const double pixelWidth = bounds.width() * pixels_.width();
        const double pixelHeight = bounds.height() * pixels_.height();
        const double scale = std::min(pixelWidth / r.width(), pixelHeight / r.height());
        const QSizeF size(std::min(bounds.width(), scale * r.width() / pixels_.width()),
                          std::min(bounds.height(), scale * r.height() / pixels_.height()));
        return QRectF(QPointF(std::max(bounds.left(), bounds.center().x() - size.width() / 2),
                              std::max(bounds.top(), bounds.center().y() - size.height() / 2)),
                      size);
    }
    bool setRatio(QSize ratio)
    {
        const QSize previous = this->ratio();
        explicitRatio_ = ratio;
        const QSize next = this->ratio();
        if (qint64(previous.width()) * next.height() == qint64(previous.height()) * next.width()) return false;
        cancelDrag();
        if (committed_.isValid())
            committed_ = fit(committed_); // only shrink within prior consent
        update();
        return true;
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
        error_.clear();
        update();
    }
    void setSelection(QRectF selection)
    {
        cancelDrag();
        committed_ = selection;
        update();
    }
    void selectFull()
    {
        commit(fit(QRectF(0, 0, 1, 1)));
    }
    void clear()
    {
        cancelDrag();
        committed_ = {};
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
            mode_ != None && draft_.isValid() ? draft_ : (committed_.isValid() ? committed_ : fit(QRectF(0, 0, 1, 1)));
        const QRectF selected = toWidget(shown);
        QPainterPath shade;
        shade.setFillRule(Qt::OddEvenFill);
        shade.addRect(frame);
        shade.addRect(selected);
        p.fillPath(shade, QColor(0, 0, 0, 145));
        p.setPen(QPen(QColor("#00aeec"), 2));
        p.setBrush(Qt::NoBrush);
        p.drawRect(selected);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor("#00aeec"));
        for (const auto &point :
             {selected.topLeft(), selected.topRight(), selected.bottomLeft(), selected.bottomRight()})
            p.drawRect(QRectF(point - QPointF(4, 4), QSizeF(8, 8)));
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
        edges_ = 0;
        press_ = normalized(e->position());
        pressWidget_ = e->position();
        const QRectF shown = committed_.isValid() ? committed_ : fit(QRectF(0, 0, 1, 1));
        origin_ = toPx(shown);
        const QRectF selected = toWidget(shown);
        if (selected.adjusted(-HandleReach, -HandleReach, HandleReach, HandleReach).contains(e->position())) {
            if (std::abs(e->position().x() - selected.left()) <= HandleReach)
                edges_ |= Left;
            else if (std::abs(e->position().x() - selected.right()) <= HandleReach)
                edges_ |= Right;
            if (std::abs(e->position().y() - selected.top()) <= HandleReach)
                edges_ |= Top;
            else if (std::abs(e->position().y() - selected.bottom()) <= HandleReach)
                edges_ |= Bottom;
            mode_ = edges_ ? Resize : Move;
        } else if (frameRect().contains(e->position()))
            mode_ = Create;
        else {
            e->ignore();
            return;
        }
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
        QRectF next;
        if (mode_ == Create) {
            const QRectF bounds(press_, now);
            next = toPx(fit(bounds.normalized()));
        } else if (mode_ == Move) {
            next = origin_;
            next.moveTo(std::clamp(origin_.x() + (now.x() - press_.x()) * w, 0.0, w - origin_.width()),
                        std::clamp(origin_.y() + (now.y() - press_.y()) * h, 0.0, h - origin_.height()));
        } else
            next = resized(origin_, QPointF(now.x() * w, now.y() * h), edges_);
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
        const bool resize = e->modifiers().testFlag(Qt::ControlModifier);
        if (e->key() == Qt::Key_A && resize) {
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
        QRectF next = toPx(committed_.isValid() ? committed_ : fit(QRectF(0, 0, 1, 1)));
        if (resize)
            next = resized(next, next.bottomRight() + QPointF(dx, dy), dx ? Right : Bottom);
        else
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
    enum Mode { None, Create, Move, Resize };
    enum Edge { Left = 1, Right = 2, Top = 4, Bottom = 8 };
    QRectF resized(const QRectF &original, QPointF cursor, int edges) const
    {
        const double ratioValue = double(ratio().width()) / ratio().height();
        const bool horizontal = edges & (Left | Right), vertical = edges & (Top | Bottom);
        const double ax = edges & Left ? original.right() : (edges & Right ? original.left() : original.center().x());
        const double ay = edges & Top ? original.bottom() : (edges & Bottom ? original.top() : original.center().y());
        const double maxW =
            horizontal ? (edges & Left ? ax : pixels_.width() - ax) : 2 * std::min(ax, pixels_.width() - ax);
        const double maxH =
            vertical ? (edges & Top ? ay : pixels_.height() - ay) : 2 * std::min(ay, pixels_.height() - ay);
        double width = horizontal ? std::max(1.0, (edges & Left ? ax - cursor.x() : cursor.x() - ax))
                                  : std::max(1.0, (edges & Top ? ay - cursor.y() : cursor.y() - ay)) * ratioValue;
        if (horizontal && vertical)
            width = std::min(width, std::max(1.0, (edges & Top ? ay - cursor.y() : cursor.y() - ay)) * ratioValue);
        width = std::max(0.0, std::min({width, maxW, maxH * ratioValue}));
        const double height = width / ratioValue;
        return QRectF(horizontal ? (edges & Left ? ax - width : ax) : ax - width / 2,
                      vertical ? (edges & Top ? ay - height : ay) : ay - height / 2, width, height);
    }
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
        auto shape = frameRect().contains(p) ? Qt::SizeAllCursor : Qt::ArrowCursor;
        const auto selected = toWidget(committed_.isValid() ? committed_ : fit(QRectF(0, 0, 1, 1)));
        if (selected.adjusted(-HandleReach, -HandleReach, HandleReach, HandleReach).contains(p)) {
            const bool x =
                std::abs(p.x() - selected.left()) <= HandleReach || std::abs(p.x() - selected.right()) <= HandleReach;
            const bool y =
                std::abs(p.y() - selected.top()) <= HandleReach || std::abs(p.y() - selected.bottom()) <= HandleReach;
            if (x && y)
                shape = (std::abs(p.x() - selected.left()) <= HandleReach) ==
                                (std::abs(p.y() - selected.top()) <= HandleReach)
                            ? Qt::SizeFDiagCursor
                            : Qt::SizeBDiagCursor;
            else if (x)
                shape = Qt::SizeHorCursor;
            else if (y)
                shape = Qt::SizeVerCursor;
        }
        setCursor(shape);
    }
    void commit(QRectF crop)
    {
        if (crop == committed_)
            return;
        committed_ = crop;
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
    int edges_ = 0;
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
        "QLineEdit { min-height: 32px; padding: 0 10px; background: #17191b; border: 1px solid #50545a; border-radius: "
        "4px; color: #f1f2f3; }"
        "QLineEdit:focus { border-color: #00aeec; }"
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
        canvas_->setSelection(acceptedCrop_);
        updateView();
    });
    connect(cropConfirm_, &QPushButton::clicked, this, [this] {
        if (!canvas_->hasImage())
            return;
        if (!canvas_->selection().isValid())
            canvas_->selectFull();
        acceptedCrop_ = canvas_->selection();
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
        if (session_ && (phase == VideoLinkSession::Phase::Idle || phase == VideoLinkSession::Phase::Ended))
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
    if (!pixelRatio.isEmpty() && (!pixelRatio.isValid() || pixelRatio.width() > 32768 || pixelRatio.height() > 32768))
        return;
    if (!canvas_->setRatio(pixelRatio)) { updateView(); return; }
    if (acceptedCrop_.isValid()) {
        acceptedCrop_ = canvas_->fit(acceptedCrop_);
        canvas_->setSelection(acceptedCrop_);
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
    acceptedCrop_ = {};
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
    const bool locate = s && entry && !transportAvailable_;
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
    const auto proposed = canvas_->selection().isValid() ? canvas_->selection() : canvas_->fit(QRectF(0, 0, 1, 1));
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
                .arg(proposed == acceptedCrop_ ? QStringLiteral("  已确认") : QStringLiteral("  待确认"));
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
    cropConfirm_->setEnabled(image && proposed.isValid());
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
