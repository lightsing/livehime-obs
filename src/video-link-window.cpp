#include "video-link-window.hpp"

#include "video-link-session.hpp"

#include <QFileDialog>
#include <QFocusEvent>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QShowEvent>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <functional>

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
    return r.isValid() && r.left() >= 0.0 && r.top() >= 0.0 && r.right() <= 1.0 + 1e-9 &&
           r.bottom() <= 1.0 + 1e-9;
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
        setAccessibleName(QStringLiteral("连线画面选区"));
        setToolTip(QStringLiteral("拖动框选；方向键移动 1 像素，Shift 为 10 像素；Ctrl+方向键调整大小；"
                                  "Ctrl+A 全画面；Delete 清除；Esc 取消拖动"));
        setCursor(Qt::ArrowCursor);
    }

    std::function<void()> edited;

    bool hasImage() const { return !image_.isNull(); }
    // Only the committed selection; an in-progress drag is never reported.
    QRectF selection() const { return committed_; }

    // Returns true if the frame shape changed and the selection was discarded.
    bool setImage(const QImage &image)
    {
        bool discarded = false;
        if (!image.isNull()) {
            error_.clear();
            const double aspect = static_cast<double>(image.width()) / image.height();
            if (aspect_ > 0 && std::abs(aspect - aspect_) / aspect_ > 0.01 && !committed_.isNull()) {
                committed_ = QRectF();
                discarded = true;
            }
            aspect_ = aspect;
        }
        if (discarded || image.isNull()) cancelDrag();
        image_ = image;
        update();
        return discarded;
    }
    // Shown in place of the picture; the stale frame is dropped so it cannot be mistaken for a live preview.
    void setError(const QString &error)
    {
        error_ = error;
        if (!error_.isEmpty()) setImage(QImage());
        update();
    }
    // Forget everything tied to the previous room/account without notifying.
    void reset()
    {
        cancelDrag();
        committed_ = QRectF();
        image_ = QImage();
        error_.clear();
        aspect_ = 0;
        update();
    }
    void selectFull() { commit(QRectF(0, 0, 1, 1)); }
    void clear()
    {
        cancelDrag();
        if (committed_.isNull()) return;
        committed_ = QRectF();
        update();
        notify();
    }
    void cancelDrag()
    {
        mode_ = None;
        draft_ = QRectF();
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        p.fillRect(rect(), QColor(24, 26, 31));
        if (image_.isNull()) {
            p.setPen(QColor(220, 222, 228));
            p.drawText(rect().adjusted(24, 24, -24, -24), Qt::AlignCenter | Qt::TextWordWrap,
                       (error_.isEmpty() ? QStringLiteral("暂无节目画面预览") : error_) +
                           QStringLiteral("\n请点击“刷新预览”重试"));
            return;
        }
        const QRectF frame = frameRect();
        p.drawImage(frame, image_);
        p.setPen(QPen(QColor(255, 255, 255, 60), 1));
        p.setBrush(Qt::NoBrush);
        p.drawRect(frame);
        const QRectF shown = dragging() ? draft_ : committed_;
        if (shown.isNull()) {
            p.setPen(QColor(255, 255, 255, 230));
            p.fillRect(QRectF(frame.left(), frame.center().y() - 14, frame.width(), 28), QColor(0, 0, 0, 150));
            p.drawText(QRectF(frame.left(), frame.center().y() - 14, frame.width(), 28), Qt::AlignCenter,
                       QStringLiteral("拖动框选共享区域"));
            return;
        }
        const QRectF sel = toWidget(shown);
        QPainterPath shade;
        shade.setFillRule(Qt::OddEvenFill);
        shade.addRect(frame);
        shade.addRect(sel);
        p.fillPath(shade, QColor(0, 0, 0, 165));
        p.setPen(QPen(QColor(255, 255, 255, 230), 1.5));
        p.drawRect(sel);
        p.setPen(QPen(QColor(0, 0, 0, 160), 1.0, Qt::DashLine));
        p.drawRect(sel.adjusted(1.5, 1.5, -1.5, -1.5));
        p.setPen(Qt::NoPen);
        p.setBrush(Qt::white);
        for (const QPointF &c : {sel.topLeft(), sel.topRight(), sel.bottomLeft(), sel.bottomRight(),
                                 QPointF(sel.center().x(), sel.top()), QPointF(sel.center().x(), sel.bottom()),
                                 QPointF(sel.left(), sel.center().y()), QPointF(sel.right(), sel.center().y())})
            p.drawRect(QRectF(c - QPointF(3.5, 3.5), QSizeF(7, 7)));
        if (hasFocus()) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(palette().highlight().color(), 2));
            p.drawRect(rect().adjusted(1, 1, -1, -1));
        }
    }

    void mousePressEvent(QMouseEvent *e) override
    {
        if (image_.isNull() || e->button() != Qt::LeftButton) { QWidget::mousePressEvent(e); return; }
        setFocus(Qt::MouseFocusReason);
        mode_ = None;
        draft_ = QRectF();
        edges_ = 0;
        moved_ = false;
        const QPointF pos = e->position();
        press_ = normalized(pos);
        pressWidget_ = pos;
        origin_ = committed_.isNull() ? QRect() : toPx(committed_);
        if (!committed_.isNull()) {
            const QRectF sel = toWidget(committed_);
            if (sel.adjusted(-HandleReach, -HandleReach, HandleReach, HandleReach).contains(pos)) {
                if (std::abs(pos.x() - sel.left()) <= HandleReach) edges_ |= Left;
                else if (std::abs(pos.x() - sel.right()) <= HandleReach) edges_ |= Right;
                if (std::abs(pos.y() - sel.top()) <= HandleReach) edges_ |= Top;
                else if (std::abs(pos.y() - sel.bottom()) <= HandleReach) edges_ |= Bottom;
                if (edges_) mode_ = Resize;
                else if (sel.contains(pos)) mode_ = Move;
            }
        }
        // A new selection can only start on the picture; the letterbox is inert.
        if (mode_ == None && frameRect().contains(pos)) mode_ = Create;
        if (mode_ == None) { e->ignore(); return; }
        e->accept();
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (image_.isNull()) { QWidget::mouseMoveEvent(e); return; }
        if (mode_ == None) {
            updateCursor(e->position());
            QWidget::mouseMoveEvent(e);
            return;
        }
        const QPointF delta = e->position() - pressWidget_;
        if (!moved_ && std::abs(delta.x()) < DragThreshold && std::abs(delta.y()) < DragThreshold) return;
        moved_ = true;
        const QPointF now = normalized(e->position());
        const int w = image_.width(), h = image_.height();
        const int nx = qRound(now.x() * w), ny = qRound(now.y() * h);
        QRect next = origin_;
        if (mode_ == Create) {
            const int ax = qRound(press_.x() * w), ay = qRound(press_.y() * h);
            int x0 = std::min(ax, nx), x1 = std::max(ax, nx), y0 = std::min(ay, ny), y1 = std::max(ay, ny);
            if (x1 == x0) { if (x1 < w) ++x1; else --x0; }
            if (y1 == y0) { if (y1 < h) ++y1; else --y0; }
            next = QRect(x0, y0, x1 - x0, y1 - y0);
        } else if (mode_ == Move) {
            const int dx = qRound((now.x() - press_.x()) * w), dy = qRound((now.y() - press_.y()) * h);
            next.moveTo(std::clamp(origin_.x() + dx, 0, w - origin_.width()),
                        std::clamp(origin_.y() + dy, 0, h - origin_.height()));
        } else {
            int l = origin_.x(), t = origin_.y(), r = origin_.x() + origin_.width(),
                b = origin_.y() + origin_.height();
            if (edges_ & Left) l = std::min(nx, r - 1);
            if (edges_ & Right) r = std::max(nx, l + 1);
            if (edges_ & Top) t = std::min(ny, b - 1);
            if (edges_ & Bottom) b = std::max(ny, t + 1);
            next = QRect(l, t, r - l, b - t);
        }
        draft_ = fromPx(next);
        update();
        e->accept();
    }
    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (mode_ == None || e->button() != Qt::LeftButton) { QWidget::mouseReleaseEvent(e); return; }
        const QRectF result = draft_;
        const bool apply = moved_ && !result.isNull();
        cancelDrag();
        if (apply) commit(result);
        updateCursor(e->position());
        e->accept();
    }
    void keyPressEvent(QKeyEvent *e) override
    {
        if (image_.isNull()) { QWidget::keyPressEvent(e); return; }
        if (e->key() == Qt::Key_Escape && mode_ != None) { cancelDrag(); e->accept(); return; }
        const int step = e->modifiers().testFlag(Qt::ShiftModifier) ? 10 : 1;
        const bool resize = e->modifiers().testFlag(Qt::ControlModifier);
        int dx = 0, dy = 0;
        switch (e->key()) {
        case Qt::Key_Left: dx = -step; break;
        case Qt::Key_Right: dx = step; break;
        case Qt::Key_Up: dy = -step; break;
        case Qt::Key_Down: dy = step; break;
        case Qt::Key_Delete: case Qt::Key_Backspace: clear(); e->accept(); return;
        case Qt::Key_A:
            if (resize) { cancelDrag(); selectFull(); e->accept(); return; }
            QWidget::keyPressEvent(e);
            return;
        default: QWidget::keyPressEvent(e); return;
        }
        cancelDrag();
        const int w = image_.width(), h = image_.height();
        QRect r = committed_.isNull() ? QRect(w / 4, h / 4, std::max(1, w / 2), std::max(1, h / 2))
                                      : toPx(committed_);
        if (committed_.isNull() || !resize) {
            r.moveTo(std::clamp(r.x() + dx, 0, w - r.width()), std::clamp(r.y() + dy, 0, h - r.height()));
        } else {
            r.setWidth(std::clamp(r.width() + dx, 1, w - r.x()));
            r.setHeight(std::clamp(r.height() + dy, 1, h - r.y()));
        }
        commit(fromPx(r));
        e->accept();
    }
    void focusInEvent(QFocusEvent *e) override { update(); QWidget::focusInEvent(e); }
    void focusOutEvent(QFocusEvent *e) override
    {
        cancelDrag();
        QWidget::focusOutEvent(e);
    }

private:
    enum Mode { None, Create, Move, Resize };
    enum Edge { Left = 1, Right = 2, Top = 4, Bottom = 8 };

    bool dragging() const { return mode_ != None && !draft_.isNull(); }
    QRect toPx(const QRectF &n) const
    {
        const int w = image_.width(), h = image_.height();
        const int x0 = std::clamp(qRound(n.left() * w), 0, w - 1), y0 = std::clamp(qRound(n.top() * h), 0, h - 1);
        const int x1 = std::clamp(qRound(n.right() * w), x0 + 1, w), y1 = std::clamp(qRound(n.bottom() * h), y0 + 1, h);
        return QRect(x0, y0, x1 - x0, y1 - y0);
    }
    QRectF fromPx(const QRect &r) const
    {
        const double w = image_.width(), h = image_.height();
        return QRectF(r.x() / w, r.y() / h, r.width() / w, r.height() / h);
    }
    QRectF frameRect() const
    {
        const QRectF avail = QRectF(rect()).adjusted(12, 12, -12, -12);
        if (image_.isNull() || avail.width() <= 0 || avail.height() <= 0) return avail;
        const double scale = std::min(avail.width() / image_.width(), avail.height() / image_.height());
        const QSizeF size(image_.width() * scale, image_.height() * scale);
        return QRectF(QPointF(avail.center().x() - size.width() / 2, avail.center().y() - size.height() / 2), size);
    }
    QRectF toWidget(const QRectF &n) const
    {
        const QRectF f = frameRect();
        return QRectF(f.left() + n.left() * f.width(), f.top() + n.top() * f.height(), n.width() * f.width(),
                      n.height() * f.height());
    }
    QPointF normalized(const QPointF &p) const
    {
        const QRectF f = frameRect();
        return QPointF(std::clamp((p.x() - f.left()) / std::max(1.0, f.width()), 0.0, 1.0),
                       std::clamp((p.y() - f.top()) / std::max(1.0, f.height()), 0.0, 1.0));
    }
    void updateCursor(const QPointF &pos)
    {
        Qt::CursorShape shape = frameRect().contains(pos) ? Qt::CrossCursor : Qt::ArrowCursor;
        if (!committed_.isNull()) {
            const QRectF sel = toWidget(committed_);
            if (sel.adjusted(-HandleReach, -HandleReach, HandleReach, HandleReach).contains(pos)) {
                const bool l = std::abs(pos.x() - sel.left()) <= HandleReach;
                const bool r = std::abs(pos.x() - sel.right()) <= HandleReach;
                const bool t = std::abs(pos.y() - sel.top()) <= HandleReach;
                const bool b = std::abs(pos.y() - sel.bottom()) <= HandleReach;
                if ((l && t) || (r && b)) shape = Qt::SizeFDiagCursor;
                else if ((r && t) || (l && b)) shape = Qt::SizeBDiagCursor;
                else if (l || r) shape = Qt::SizeHorCursor;
                else if (t || b) shape = Qt::SizeVerCursor;
                else if (sel.contains(pos)) shape = Qt::SizeAllCursor;
            }
        }
        setCursor(shape);
    }
    void commit(const QRectF &r)
    {
        if (r == committed_) return;
        committed_ = r;
        update();
        notify();
    }
    void notify()
    {
        if (edited) edited();
    }

    QImage image_;
    QString error_;
    QRectF committed_, draft_;
    QRect origin_;
    QPointF press_, pressWidget_;
    double aspect_ = 0;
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
    resize(620, 520);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 10, 12, 10);
    layout->setSpacing(6);

    phase_ = label(this);
    phase_->setObjectName(QStringLiteral("videoLinkPhase"));
    auto font = phase_->font();
    font.setBold(true);
    phase_->setFont(font);
    layout->addWidget(phase_);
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
    runtime_ = new QPushButton(QStringLiteral("选择官方直播姬目录…"), this);
    runtime_->setObjectName(QStringLiteral("videoLinkRuntime"));
    runtime_->setAutoDefault(false);
    runtime_->setToolTip(QStringLiteral("选择已安装的官方直播姬目录，或其解压后的目录"));
    auto *runtimeRow = new QHBoxLayout;
    runtimeRow->addWidget(runtime_);
    runtimeRow->addStretch();
    layout->addLayout(runtimeRow);

    canvas_ = new VideoLinkCanvas(this);
    layout->addWidget(canvas_, 1);

    auto *tools = new QHBoxLayout;
    selection_ = label(this);
    selection_->setObjectName(QStringLiteral("videoLinkSelection"));
    refresh_ = new QPushButton(QStringLiteral("刷新预览"), this);
    refresh_->setObjectName(QStringLiteral("videoLinkRefresh"));
    full_ = new QPushButton(QStringLiteral("完整画面"), this);
    full_->setObjectName(QStringLiteral("videoLinkFull"));
    clear_ = new QPushButton(QStringLiteral("清除"), this);
    clear_->setObjectName(QStringLiteral("videoLinkClear"));
    tools->addWidget(selection_, 1);
    for (auto *b : {refresh_, full_, clear_}) {
        b->setAutoDefault(false);
        tools->addWidget(b);
    }
    layout->addLayout(tools);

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
    invite_ = new QPushButton(QStringLiteral("发送邀请"), this);
    invite_->setObjectName(QStringLiteral("videoLinkInvite"));
    inviteRow->addWidget(uidLabel);
    inviteRow->addWidget(uid_, 1);
    inviteRow->addWidget(invite_);
    layout->addLayout(inviteRow);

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
    leave_ = new QPushButton(QStringLiteral("挂断"), this);
    leave_->setObjectName(QStringLiteral("videoLinkLeave"));
    close_ = new QPushButton(QStringLiteral("关闭窗口"), this);
    close_->setObjectName(QStringLiteral("videoLinkClose"));
    close_->setToolTip(QStringLiteral("关闭窗口不会结束已建立的连线"));
    for (auto *b : {invite_, accept_, reject_, cancel_, leave_, close_}) b->setAutoDefault(false);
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
        if (!canvas_->hasImage()) return;
        canvas_->selectFull();
        canvas_->setFocus();
    });
    connect(clear_, &QPushButton::clicked, canvas_, [this] { canvas_->clear(); });
    connect(uid_, &QLineEdit::textChanged, this, [this] { updateView(); });
    connect(uid_, &QLineEdit::returnPressed, invite_, &QPushButton::click);
    connect(runtime_, &QPushButton::clicked, this, [this] {
        const QString directory = chooseRuntimeDirectory();
        // The call state may have changed while the chooser was open.
        const auto phase = session_ ? session_->phase() : VideoLinkSession::Phase::Idle;
        if (!directory.isEmpty() && session_ && (phase == VideoLinkSession::Phase::Idle || phase == VideoLinkSession::Phase::Ended))
            emit runtimeDirectorySelected(directory);
    });
    connect(close_, &QPushButton::clicked, this, &QWidget::close);
    connect(invite_, &QPushButton::clicked, this, [this] {
        qint64 uid = 0;
        if (session_ && session_->canInvite() && transportAvailable_ && validCrop(canvas_->selection()) &&
            canvas_->hasImage() && uidValid(&uid))
            session_->invite(uid);
    });
    connect(accept_, &QPushButton::clicked, this, [this] {
        if (session_ && session_->canAccept() && transportAvailable_ && validCrop(canvas_->selection()) &&
            canvas_->hasImage())
            session_->accept();
    });
    connect(reject_, &QPushButton::clicked, this, [this] { if (session_ && session_->canReject()) session_->reject(); });
    connect(cancel_, &QPushButton::clicked, this, [this] { if (session_ && session_->canCancel()) session_->cancel(); });
    connect(leave_, &QPushButton::clicked, this, [this] { if (session_ && session_->canLeave()) session_->leave(); });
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
    const QRectF r = canvas_->selection();
    return validCrop(r) ? r : QRectF();
}

void VideoLinkWindow::setTransportStatus(bool available, const QString &reason)
{
    transportAvailable_ = available;
    transportReason_ = reason.trimmed();
    updateView();
}

void VideoLinkWindow::setProgramPreview(const QImage &image)
{
    if (!isVisible()) return;
    const bool discarded = canvas_->setImage(image);
    if (discarded) onCropEdited();
    else updateView();
}

void VideoLinkWindow::setPreviewError(const QString &reason)
{
    canvas_->setError(reason.trimmed());
    updateView();
}

QString VideoLinkWindow::chooseRuntimeDirectory()
{
    return QFileDialog::getExistingDirectory(this, QStringLiteral("选择官方直播姬安装或解压目录"));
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
        canvas_->reset();
        onCropEdited();
        if (isVisible()) emit previewRequested();
        return;
    }
    updateView();
}

void VideoLinkWindow::onCropEdited()
{
    const QRectF crop = selectedCrop();
    if (crop != lastCrop_) {
        lastCrop_ = crop;
        emit cropChanged(crop);
    }
    updateView();
}

bool VideoLinkWindow::uidValid(qint64 *uid) const
{
    bool ok = false;
    const qint64 value = uid_->text().toLongLong(&ok);
    if (uid && ok) *uid = value;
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
    transport_->setText((transportReason_.isEmpty() ? QStringLiteral("视频连线服务暂不可用")
                                                     : QStringLiteral("视频连线服务暂不可用：") + transportReason_) +
                        (locate ? QStringLiteral("\n已测试版本：直播姬 5.15.0.7025") : QString()));
    transport_->setVisible(!transportAvailable_ && (entry || incoming));
    runtime_->setVisible(locate);

    const bool image = canvas_->hasImage();
    const QRectF crop = selectedCrop();
    const bool cropOk = !crop.isNull();
    if (cropOk) {
        const QString text = QStringLiteral("共享区域：左 %1%  上 %2%  宽 %3%  高 %4%")
                                 .arg(crop.left() * 100, 0, 'f', 1).arg(crop.top() * 100, 0, 'f', 1)
                                 .arg(crop.width() * 100, 0, 'f', 1).arg(crop.height() * 100, 0, 'f', 1);
        selection_->setText(text);
        canvas_->setAccessibleDescription(text);
    } else {
        selection_->setText(QStringLiteral("尚未选择共享区域"));
        canvas_->setAccessibleDescription(selection_->text());
    }

    const bool canInvite = s && session_->canInvite();
    const bool canAccept = s && session_->canAccept();
    const bool selectionReady = image && cropOk;
    const bool uidOk = uidValid();
    refresh_->setEnabled(true);
    full_->setEnabled(image);
    clear_->setEnabled(!canvas_->selection().isNull());
    // Phase decides what is shown; the session's can*() flags decide what is enabled.
    uidLabel_->setVisible(entry);
    uid_->setVisible(entry);
    invite_->setVisible(entry);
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
        if (!transportAvailable_) hint = QStringLiteral("服务暂不可用，无法%1").arg(incoming ? QStringLiteral("接受") : QStringLiteral("邀请"));
        else if (!image) hint = QStringLiteral("需要先获取节目预览");
        else if (!cropOk) hint = QStringLiteral("请先框选共享区域，或点“完整画面”");
        else if (entry && !uidOk) hint = QStringLiteral("请输入对方 UID");
    }
    hint_->setText(hint);
    hint_->setVisible(!hint.isEmpty());
}
} // namespace livehime
