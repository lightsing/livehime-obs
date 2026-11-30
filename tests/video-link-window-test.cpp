#include "video-link-session.hpp"
#include "video-link-window.hpp"
#include <QApplication>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace livehime;
namespace {
void check(bool ok, const char *why)
{
    if (!ok) {
        std::fprintf(stderr, "%s\n", why);
        std::exit(1);
    }
}
bool closeTo(double a, double b, double tolerance) { return std::abs(a - b) <= tolerance; }
bool nearRect(const QRectF &a, const QRectF &b, double tolerance)
{
    return closeTo(a.left(), b.left(), tolerance) && closeTo(a.top(), b.top(), tolerance) &&
           closeTo(a.width(), b.width(), tolerance) && closeTo(a.height(), b.height(), tolerance);
}

QJsonObject invitation(const QString &session = "s1", qint64 uid = 7, qint64 initiator = 8, qint64 peer = 7)
{
    return {{"cmd", "UNIVERSAL_INTERACT_INVITATION"}, {"data", QJsonObject{{"uid", uid}, {"initiator", initiator},
        {"peer_uid", peer}, {"biz_session_id", session}, {"biz_label", "universal_multi_conn"},
        {"source", 0}, {"invitation_timeout", 60}, {"user_info", QJsonObject{{"uname", "Peer"}}}}}};
}
QJsonObject join(const QString &session = "s1", qint64 uid = 7)
{
    return {{"cmd", "UNIVERSAL_INTERACT_JOIN"}, {"data", QJsonObject{{"uid", uid}, {"biz_session_id", session},
        {"rtc_channel_id", "r1"}, {"join_token", "synthetic"}, {"enable_video", true},
        {"biz_label", "universal_multi_conn"}}}};
}

// Four distinct quadrants so a screenshot shows exactly which part is selected.
QImage quadrants(int width, int height)
{
    QImage image(width, height, QImage::Format_RGB32);
    QPainter painter(&image);
    painter.fillRect(0, 0, width / 2, height / 2, QColor(214, 69, 65));
    painter.fillRect(width / 2, 0, width - width / 2, height / 2, QColor(46, 160, 67));
    painter.fillRect(0, height / 2, width / 2, height - height / 2, QColor(47, 111, 228));
    painter.fillRect(width / 2, height / 2, width - width / 2, height - height / 2, QColor(234, 190, 40));
    return image;
}

QRectF frameOf(const QWidget *canvas, const QSize &image)
{
    const QRectF avail = QRectF(canvas->rect()).adjusted(12, 12, -12, -12);
    const double scale = std::min(avail.width() / image.width(), avail.height() / image.height());
    const QSizeF size(image.width() * scale, image.height() * scale);
    return QRectF(QPointF(avail.center().x() - size.width() / 2, avail.center().y() - size.height() / 2), size);
}
QPointF at(const QRectF &frame, double x, double y)
{
    return QPointF(frame.left() + x * frame.width(), frame.top() + y * frame.height());
}

void mouse(QWidget *target, QEvent::Type type, const QPointF &position)
{
    const bool pressed = type != QEvent::MouseButtonRelease;
    QMouseEvent event(type, position, target->mapToGlobal(position), Qt::LeftButton,
                      pressed ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(target, &event);
}
void press(QWidget *target, const QPointF &p) { mouse(target, QEvent::MouseButtonPress, p); }
void move(QWidget *target, const QPointF &p) { mouse(target, QEvent::MouseMove, p); }
void release(QWidget *target, const QPointF &p) { mouse(target, QEvent::MouseButtonRelease, p); }
void key(QWidget *target, int code, Qt::KeyboardModifiers modifiers = Qt::NoModifier)
{
    QKeyEvent event(QEvent::KeyPress, code, modifiers);
    QApplication::sendEvent(target, &event);
}

template <class T> T *child(QWidget &window, const char *name)
{
    auto *found = window.findChild<T *>(QString::fromLatin1(name));
    check(found != nullptr, name);
    return found;
}

struct Call { VideoLinkCommand command; Callback<QJsonObject> done; };

// The real chooser is a native modal; tests answer it with a canned result.
class TestWindow final : public VideoLinkWindow {
public:
    using VideoLinkWindow::VideoLinkWindow;
    QString nextDirectory;
    int picks = 0;

protected:
    QString chooseRuntimeDirectory() override
    {
        ++picks;
        return nextDirectory;
    }
};
} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QString screenshot;
    for (int i = 1; i + 1 < argc; ++i)
        if (QString::fromLocal8Bit(argv[i]) == "--screenshot") screenshot = QString::fromLocal8Bit(argv[i + 1]);

    QList<Call> calls;
    VideoLinkSession session([&](const VideoLinkCommand &c, Callback<QJsonObject> done) { calls.append({c, std::move(done)}); });
    int leaves = 0;
    QObject::connect(&session, &VideoLinkSession::leaveRequested, &session, [&] { ++leaves; });
    session.setContext(1, 7, 123, true);

    TestWindow window(&session, nullptr);
    int previews = 0;
    QList<QRectF> crops;
    QStringList selectedDirectories;
    QObject::connect(&window, &VideoLinkWindow::runtimeDirectorySelected, &window,
                     [&](const QString &directory) { selectedDirectories.append(directory); });
    QObject::connect(&window, &VideoLinkWindow::previewRequested, &window, [&] { ++previews; });
    QObject::connect(&window, &VideoLinkWindow::cropChanged, &window, [&](QRectF c) { crops.append(c); });
    window.resize(640, 520);
    window.show();
    QApplication::processEvents();

    auto *canvas = child<QWidget>(window, "videoLinkCanvas");
    auto *invite = child<QPushButton>(window, "videoLinkInvite");
    auto *accept = child<QPushButton>(window, "videoLinkAccept");
    auto *leave = child<QPushButton>(window, "videoLinkLeave");
    auto *runtime = child<QPushButton>(window, "videoLinkRuntime");
    auto *full = child<QPushButton>(window, "videoLinkFull");
    auto *uid = child<QLineEdit>(window, "videoLinkUid");
    auto *selectionLabel = child<QLabel>(window, "videoLinkSelection");
    auto *transportLabel = child<QLabel>(window, "videoLinkTransport");
    check(canvas->width() >= 320 && canvas->height() >= 180, "canvas keeps a usable low-resolution size");
    check(previews == 1, "opening requests one preview");
    check(!window.selectedCrop().isValid() && crops.isEmpty(), "no selection before user action");
    check(!full->isEnabled(), "full frame needs a real preview");

    // Gating: transport, preview, selection and peer are each required.
    uid->setText("8");
    check(!invite->isEnabled(), "no invite without transport, preview or selection");
    window.setTransportStatus(true, QString());
    check(!transportLabel->isVisibleTo(&window) && !invite->isEnabled(), "transport alone is not enough");
    window.setProgramPreview(quadrants(400, 100));
    check(full->isEnabled() && !invite->isEnabled(), "preview alone is not enough");
    check(!window.selectedCrop().isValid() && crops.isEmpty(), "a preview does not select anything");

    // Wide frame has letterbox bands above and below.
    QRectF frame = frameOf(canvas, QSize(400, 100));
    check(frame.top() > 40 && closeTo(frame.width(), canvas->width() - 24, 0.5), "wide frame is letterboxed vertically");
    press(canvas, at(frame, 0.25, 0.25));
    move(canvas, at(frame, 0.5, 0.5));
    move(canvas, at(frame, 0.75, 0.75));
    check(!window.selectedCrop().isValid() && crops.isEmpty(), "a drag in progress is not reported as the crop");
    key(canvas, Qt::Key_Escape);
    release(canvas, at(frame, 0.75, 0.75));
    check(!window.selectedCrop().isValid() && crops.isEmpty(), "Esc cancels the drag");
    press(canvas, at(frame, 0.25, 0.25));
    move(canvas, at(frame, 0.5, 0.5));
    move(canvas, at(frame, 0.75, 0.75));
    check(crops.isEmpty(), "no signal during drag");
    release(canvas, at(frame, 0.75, 0.75));
    check(crops.size() == 1 && nearRect(window.selectedCrop(), QRectF(0.25, 0.25, 0.5, 0.5), 0.02),
          "horizontal letterbox maps to the picture, not the widget");
    key(canvas, Qt::Key_Delete);
    check(!window.selectedCrop().isValid() && !crops.last().isValid(), "Delete clears the selection");
    const int before = crops.size();
    press(canvas, QPointF(frame.center().x(), frame.top() - 8));
    move(canvas, at(frame, 0.5, 0.5));
    release(canvas, at(frame, 0.5, 0.5));
    check(!window.selectedCrop().isValid() && crops.size() == before, "a drag started in the letterbox is ignored");

    // Tall frame has pillars; a different shape discards any old selection.
    window.setProgramPreview(quadrants(100, 400));
    frame = frameOf(canvas, QSize(100, 400));
    check(frame.left() > 40, "tall frame is letterboxed horizontally");
    press(canvas, QPointF(frame.left() - 8, frame.center().y()));
    move(canvas, at(frame, 0.5, 0.5));
    release(canvas, at(frame, 0.5, 0.5));
    check(!window.selectedCrop().isValid(), "pillarbox start is ignored");
    press(canvas, at(frame, 0.25, 0.25));
    move(canvas, at(frame, 0.75, 0.75));
    release(canvas, at(frame, 0.75, 0.75));
    check(nearRect(window.selectedCrop(), QRectF(0.25, 0.25, 0.5, 0.5), 0.02), "vertical letterbox maps correctly");
    window.setProgramPreview(quadrants(100, 100));
    check(!window.selectedCrop().isValid() && !crops.last().isValid(), "a different frame shape discards the selection");

    // Pixel-scale selection on a small real preview, then keyboard refinement.
    window.setProgramPreview(quadrants(64, 36));
    frame = frameOf(canvas, QSize(64, 36));
    press(canvas, at(frame, 10.0 / 64, 10.0 / 36));
    move(canvas, at(frame, 12.0 / 64, 12.0 / 36));
    release(canvas, at(frame, 12.0 / 64, 12.0 / 36));
    check(nearRect(window.selectedCrop(), QRectF(10.0 / 64, 10.0 / 36, 2.0 / 64, 2.0 / 36), 1e-6),
          "two-pixel selection is accepted and pixel aligned");
    key(canvas, Qt::Key_Right, Qt::ControlModifier);
    check(nearRect(window.selectedCrop(), QRectF(10.0 / 64, 10.0 / 36, 3.0 / 64, 2.0 / 36), 1e-6), "Ctrl+Right resizes by one pixel");
    key(canvas, Qt::Key_Down);
    check(nearRect(window.selectedCrop(), QRectF(10.0 / 64, 11.0 / 36, 3.0 / 64, 2.0 / 36), 1e-6), "Down moves by one pixel");

    // Explicit full-frame choice and invitation gating.
    full->click();
    check(window.selectedCrop() == QRectF(0, 0, 1, 1) && selectionLabel->text().contains("宽 100.0%"), "full frame is explicit");
    check(invite->isEnabled(), "provider, selection and peer enable the invite");
    window.setTransportStatus(false, "测试原因");
    check(!invite->isEnabled() && transportLabel->isVisibleTo(&window) && transportLabel->text().contains("测试原因"),
          "backend capability is required and explained");
    check(runtime->isVisibleTo(&window) && transportLabel->text().contains("5.15.0.7025") &&
              transportLabel->text().count(QStringLiteral("测试原因")) == 1,
          "idle users can locate the tested runtime");
    window.nextDirectory = QString();
    runtime->click();
    check(window.picks == 1 && selectedDirectories.isEmpty(), "cancelling the chooser emits nothing");
    window.nextDirectory = "D:/Livehime";
    runtime->click();
    check(window.picks == 2 && selectedDirectories == QStringList{"D:/Livehime"}, "chosen directory is emitted");
    window.setTransportStatus(true, QString());
    window.setPreviewError("当前画面为 HDR，暂不支持预览");
    check(!runtime->isVisibleTo(&window) && !full->isEnabled() && child<QPushButton>(window, "videoLinkRefresh")->isEnabled(),
          "a preview error hides the runtime selector, drops the frame and keeps retry");
    window.setProgramPreview(quadrants(64, 36));
    check(full->isEnabled(), "a successful preview recovers from the error");
    window.setTransportStatus(true, QString());
    uid->setText("0");
    check(!invite->isEnabled(), "invalid peer disables the invite");
    uid->setText("8");
    invite->click();
    check(calls.size() == 1 && calls[0].command.operation == VideoLinkOp::Invite && calls[0].command.peerUid == 8,
          "invite uses the entered peer");
    calls.clear();

    // Room change resets everything tied to the old context.
    const int previewsBefore = previews;
    session.setContext(1, 7, 124, true);
    check(!window.selectedCrop().isValid() && !crops.last().isValid() && uid->text().isEmpty() && !full->isEnabled(),
          "room change drops selection, peer and preview");
    check(previews == previewsBefore + 1, "room change requests a fresh preview");
    window.setProgramPreview(quadrants(64, 36));
    full->click();
    check(window.selectedCrop().isValid(), "selection can be made again");
    session.setContext(2, 9, 124, true);
    check(!window.selectedCrop().isValid() && !crops.last().isValid(), "account change drops the selection");

    // Closing the control window never hangs up an established call.
    session.setContext(3, 7, 123, true);
    window.setProgramPreview(quadrants(64, 36));
    session.receive({invitation()});
    check(session.canAccept() && !accept->isEnabled(), "accept needs a selection");
    check(accept->isVisibleTo(&window) && !invite->isVisibleTo(&window) &&
              child<QLabel>(window, "videoLinkInvitation")->isVisibleTo(&window),
          "incoming shows acceptance and hides the invite form");
    full->click();
    check(accept->isEnabled(), "accept becomes available with provider and selection");
    accept->click();
    check(calls.size() == 1 && calls[0].command.operation == VideoLinkOp::Accept, "accept command sent once");
    session.receive({join()});
    calls.takeFirst().done(QJsonObject{});
    check(calls.size() == 1 && calls[0].command.operation == VideoLinkOp::Info, "grant waits for a roster query");
    QJsonObject own, peerMember;
    own.insert("uid", 7);
    own.insert("room_id", 123);
    peerMember.insert("uid", 8);
    peerMember.insert("room_id", 456);
    QJsonArray members;
    members.append(own);
    members.append(peerMember);
    QJsonObject roster;
    roster.insert("biz_session_id", "s1");
    roster.insert("business_label", "universal_multi_conn");
    roster.insert("members", members);
    calls.takeFirst().done(roster);
    session.setMediaState(VideoLinkSession::MediaState::Joined);
    check(session.phase() == VideoLinkSession::Phase::Connected && leave->isVisibleTo(&window), "call is connected");
    check(!invite->isVisibleTo(&window) && !uid->isVisibleTo(&window) && !accept->isVisibleTo(&window) &&
              !child<QLabel>(window, "videoLinkInvitation")->isVisibleTo(&window),
          "invite form and stale invitation copy are hidden during a call");
    window.setTransportStatus(false, "x");
    check(!runtime->isVisibleTo(&window), "runtime directory cannot change during a call");
    window.setTransportStatus(true, QString());
    check(child<QLabel>(window, "videoLinkPhase")->text() == session.phaseLabel(), "phase text comes from the session");
    window.close();
    QApplication::processEvents();
    check(!window.isVisible() && leaves == 0 && calls.isEmpty() && session.phase() == VideoLinkSession::Phase::Connected,
          "closing the window keeps the call");
    window.setProgramPreview(quadrants(64, 36));
    window.show();
    QApplication::processEvents();
    check(previews >= previewsBefore + 2 && !full->isEnabled(), "reopen requests a new preview; hidden frames were not kept");
    leave->click();
    check(leaves == 1 && calls.size() == 1 && calls[0].command.operation == VideoLinkOp::Leave, "explicit hangup works");
    calls.takeFirst().done(QJsonObject{});

    for (auto *text : window.findChildren<QLabel *>())
        check(text->textFormat() == Qt::PlainText, "labels are plain text");

    {
        VideoLinkSession signedOut([](const VideoLinkCommand &, Callback<QJsonObject>) {});
        VideoLinkWindow idle(&signedOut, nullptr);
        idle.show();
        QApplication::processEvents();
        auto *idleInvite = child<QPushButton>(idle, "videoLinkInvite");
        check(idleInvite->isVisibleTo(&idle) && !idleInvite->isEnabled() && !child<QLineEdit>(idle, "videoLinkUid")->isEnabled(),
              "signed-out users see a disabled invite form");
    }

    if (!screenshot.isEmpty()) {
        // Honest idle example: a fresh context, a real preview and a partial crop made by dragging.
        session.setContext(4, 7, 123, true);
        check(session.phase() == VideoLinkSession::Phase::Idle && calls.isEmpty(), "screenshot starts idle");
        window.setTransportStatus(true, QString());
        window.setProgramPreview(quadrants(1280, 720));
        uid->setText("10001");
        QApplication::processEvents();
        const QRectF shot = frameOf(canvas, QSize(1280, 720));
        press(canvas, at(shot, 0.1, 0.15));
        move(canvas, at(shot, 0.35, 0.4));
        move(canvas, at(shot, 0.6, 0.7));
        release(canvas, at(shot, 0.6, 0.7));
        check(window.selectedCrop().isValid() && window.selectedCrop() != QRectF(0, 0, 1, 1) && invite->isEnabled(),
              "screenshot shows a partial crop ready to invite");
        check(window.grab().save(screenshot), "screenshot saved");
    }
    return 0;
}
