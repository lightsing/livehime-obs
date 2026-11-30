#include "video-link-session.hpp"
#include "video-link-window.hpp"
#include "video-link-friends.hpp"
#include "video-link-capture-format.hpp"
#include <QApplication>
#include <QComboBox>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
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
        std::fprintf(stderr, "FAIL: %s\n", why);
        std::exit(1);
    }
}
bool near(double a, double b, double tolerance = 1e-7)
{
    return std::abs(a - b) <= tolerance;
}
template <class T> T *child(QWidget &w, const char *name)
{
    auto *p = w.findChild<T *>(QString::fromLatin1(name));
    check(p, name);
    return p;
}
QJsonObject invitation(const QString &session = "s1", qint64 uid = 7, qint64 initiator = 8, qint64 peer = 7)
{
    return {{"cmd", "UNIVERSAL_INTERACT_INVITATION"},
            {"data", QJsonObject{{"uid", uid},
                                 {"initiator", initiator},
                                 {"peer_uid", peer},
                                 {"biz_session_id", session},
                                 {"biz_label", "universal_multi_conn"},
                                 {"source", 0},
                                 {"invitation_timeout", 60},
                                 {"user_info", QJsonObject{{"uname", "Peer"}}}}}};
}
QJsonObject join(const QString &session = "s1", qint64 uid = 7)
{
    return {{"cmd", "UNIVERSAL_INTERACT_JOIN"},
            {"data", QJsonObject{{"uid", uid},
                                 {"biz_session_id", session},
                                 {"rtc_channel_id", "r1"},
                                 {"join_token", "synthetic"},
                                 {"enable_video", true},
                                 {"biz_label", "universal_multi_conn"}}}};
}

struct Call {
    VideoLinkCommand command;
    Callback<QJsonObject> done;
};
QImage preview(QSize original)
{
    QImage image(original.scaled(QSize(640, 360), Qt::KeepAspectRatio), QImage::Format_RGBA8888);
    QPainter p(&image);
    p.fillRect(image.rect(), QColor("#344d65"));
    p.fillRect(QRect(0, 0, image.width() / 2, image.height() / 2), QColor("#d64541"));
    p.fillRect(QRect(image.width() / 2, image.height() / 2, image.width() / 2, image.height() / 2), QColor("#2ea043"));
    p.end();
    image.setText("livehime.program.width", QString::number(original.width()));
    image.setText("livehime.program.height", QString::number(original.height()));
    return image;
}
void aspect(QRectF crop, QSize source, double expected)
{
    if (!crop.isValid())
        std::fprintf(stderr, "Invalid crop for %dx%d at ratio %.8f\n", source.width(), source.height(), expected);
    check(crop.isValid(), "valid crop");
    const double width = crop.width() * source.width(), height = crop.height() * source.height();
    // Native dimensions use integer division on the constrained axis.
    check(std::min(std::abs(width - height * expected), std::abs(height - width / expected)) < 1.0 + 1e-6,
          "aspect follows native integer pixel rounding");
    check(crop.x() >= -1e-8 && crop.y() >= -1e-8 && crop.right() <= 1 + 1e-8 && crop.bottom() <= 1 + 1e-8,
          "crop stays within Program");
}
QRectF frameOf(QWidget *canvas, QSize source)
{
    const auto available = QRectF(canvas->rect()).adjusted(12, 12, -12, -12);
    const double scale = std::min(available.width() / source.width(), available.height() / source.height());
    const QSizeF size(source.width() * scale, source.height() * scale);
    return QRectF(available.center() - QPointF(size.width() / 2, size.height() / 2), size);
}
QPointF point(QRectF f, QPointF n)
{
    return QPointF(f.x() + n.x() * f.width(), f.y() + n.y() * f.height());
}
void mouse(QWidget *target, QEvent::Type type, QPointF p)
{
    QMouseEvent e(type, p, target->mapToGlobal(p), Qt::LeftButton,
                  type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(target, &e);
}
void key(QWidget *target, int code, Qt::KeyboardModifiers modifiers = Qt::NoModifier)
{
    QKeyEvent e(QEvent::KeyPress, code, modifiers);
    QApplication::sendEvent(target, &e);
}
} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QString screenshot;
    for (int i = 1; i + 1 < argc; ++i)
        if (QString::fromLocal8Bit(argv[i]) == "--screenshot")
            screenshot = QString::fromLocal8Bit(argv[i + 1]);
    int requests = 0;
    QList<Call> calls;
    VideoLinkSession session([&](const VideoLinkCommand &command, Callback<QJsonObject> done) {
        ++requests;
        calls.append({command, std::move(done)});
    });
    session.setContext(1, 7, 123, true);
    VideoLinkWindow window(&session, nullptr);
    auto *microphone = child<QComboBox>(window, "videoLinkMicrophone");
    int microphoneChanges = 0;
    QObject::connect(&window, &VideoLinkWindow::microphoneChanged, &window, [&](const QString &) { ++microphoneChanges; });
    check(window.selectedMicrophoneUuid().isEmpty() && microphone->currentData().toString().isEmpty(),
          "microphone is disabled until explicitly selected");
    window.setMicrophoneInputs({{"mic-a", "OBS microphone A"}, {"mic-b", "OBS microphone B"}});
    check(microphone->count() == 3 && microphone->currentIndex() == 0 && microphoneChanges == 0,
          "existing input inventory never selects an input automatically");
    microphone->setCurrentIndex(1);
    check(window.selectedMicrophoneUuid() == "mic-a" && microphoneChanges == 1,
          "explicit selection identifies the OBS microphone by UUID");
    window.setMicrophoneInputs({{"mic-a", "Renamed microphone"}, {"mic-b", "OBS microphone B"}});
    check(microphone->currentText() == "Renamed microphone" && microphoneChanges == 1,
          "renaming retains the selected UUID without replacing capture");
    window.setMicrophoneInputs({{"mic-b", "OBS microphone B"}});
    check(window.selectedMicrophoneUuid() == "mic-a" && microphone->currentData().toString() == "mic-a" &&
          microphone->currentText().contains(QStringLiteral("未发送")) && microphoneChanges == 1,
          "removal preserves unavailable UUID and never falls back to another input");
    check(!(microphone->model()->flags(microphone->model()->index(microphone->currentIndex(), 0)) & Qt::ItemIsEnabled),
          "removed microphone is an unavailable placeholder rather than a selectable input");
    microphone->setCurrentIndex(1);
    check(window.selectedMicrophoneUuid() == "mic-b" && microphoneChanges == 2,
          "explicit switch selects another existing microphone");
    microphone->setCurrentIndex(0);
    check(window.selectedMicrophoneUuid().isEmpty() && microphoneChanges == 3,
          "explicit unset disables microphone sending");
    window.setSelectedMicrophoneUuid("stored-missing");
    window.setMicrophoneInputs({{"mic-c", "New microphone"}});
    check(window.selectedMicrophoneUuid() == "stored-missing" && microphoneChanges == 3,
          "restored unavailable UUID never adopts a newly added microphone");
    window.setSelectedMicrophoneUuid({});
    QList<Callback<QJsonObject>> friendReads;
    VideoLinkFriends friends([&](const QString &, Callback<QJsonObject> done) { friendReads.append(std::move(done)); });
    friends.setContext(1, 7, 123, true);
    window.setFriendsModel(&friends);
    int previews = 0, setups = 0;
    QList<QRectF> crops;
    QObject::connect(&window, &VideoLinkWindow::previewRequested, &window, [&] { ++previews; });
    QObject::connect(&window, &VideoLinkWindow::runtimeSetupRequested, &window, [&] { ++setups; });
    QObject::connect(&window, &VideoLinkWindow::cropChanged, &window, [&](QRectF c) { crops.append(c); });
    window.show();
    QApplication::processEvents();
    auto *canvas = child<QWidget>(window, "videoLinkCanvas");
    auto *confirm = child<QPushButton>(window, "videoLinkCropConfirm");
    auto *cancel = child<QPushButton>(window, "videoLinkCropCancel");
    auto *invite = child<QPushButton>(window, "videoLinkInvite");
    auto *uid = child<QLineEdit>(window, "videoLinkUid");
    auto *runtime = child<QPushButton>(window, "videoLinkRuntime");
    auto *selection = child<QLabel>(window, "videoLinkSelection");
    check(previews == 1 && !confirm->isEnabled(), "opening requests preview without approving any crop");
    auto *friendOpen = child<QPushButton>(window, "videoLinkFriendsOpen");
    auto *friendList = child<QListWidget>(window, "videoLinkFriendsList");
    auto *friendUse = child<QPushButton>(window, "videoLinkFriendsUse");
    check(friendReads.isEmpty(), "opening unlocked control panel never automatically fetches friends");
    friendOpen->click();
    check(friendReads.size() == 1 && requests == 0, "friend entry explicitly requests one read and never invites");
    friendReads.takeFirst()(QJsonObject{{"end", true}, {"users", QJsonArray{
        QJsonObject{{"uid", 8}, {"uname", "Test friend"}, {"can_status", 999}},
        QJsonObject{{"uid", 9}, {"uname", "Unavailable friend"}, {"reason", QStringLiteral("主播未开播")}}}}});
    friendList->setCurrentRow(1);
    check(!friendUse->isEnabled(), "server unavailable reason is shown without selectable invitation shortcut");
    friendList->setCurrentRow(0); friendUse->click();
    check(uid->text() == "8" && requests == 0 && !invite->isEnabled(), "choosing friend fills UID but retains explicit crop and invite consent");
    check(!runtime->text().contains(QStringLiteral("目录")), "automatic preparation replaces manual runtime chooser");
    runtime->click();
    check(setups == 1, "runtime retry emits setup request");
    for (auto *label : window.findChildren<QLabel *>())
        check(!label->text().contains("5.15"), "no hardcoded old runtime version");
    window.setTransportStatus(true, {});
    uid->setText("8");
    window.setRuntimeDetails(QStringLiteral("当前组件：离线测试版本"));
    check(child<QLabel>(window, "videoLinkTransport")->text().contains(QStringLiteral("离线测试版本")),
          "available runtime retains actual version details");
    window.setProgramPreview(preview(QSize(1920, 1080)));
    QApplication::processEvents();
    check(window.programSize() == QSize(1920, 1080), "preview retains original Program dimensions");
    check(!window.selectedCrop().isValid() && !invite->isEnabled() && crops.isEmpty(),
          "centered default is a draft until explicit confirm");
    confirm->click();
    check(crops.size() == 1 && confirm->text() == QStringLiteral("已确定") && !confirm->isEnabled(),
          "confirm publishes one explicit crop and visibly disables the completed action");
    confirm->click();
    check(crops.size() == 1, "repeated confirmation cannot republish an unchanged selection");
    aspect(window.selectedCrop(), QSize(1920, 1080), 5.0 / 4);
    const QRectF nativeLandscape(285.0 / 1920, 0, 1350.0 / 1920, 1);
    check(window.selectedCrop() == nativeLandscape && invite->isEnabled(),
          "native landscape initial1000x800 gives1350x1080 at285,0");
    window.setCaptureAspectRatio(QSize(640, 720));
    const QRectF narrowCentered(480.0 / 1920, 0, 960.0 / 1920, 1);
    check(window.selectedCrop() == narrowCentered,
          "new640x720 template immediately gives960x1080 at480,0");
    window.setCaptureAspectRatio(QSize(1000, 800));
    check(window.selectedCrop() == nativeLandscape, "A to B to A restores original consent without nested shrinking");
    window.setCaptureAspectRatio(QSize(640, 720));
    const auto beforeKey = window.selectedCrop();
    key(canvas, Qt::Key_Right);
    check(confirm->isEnabled() && confirm->text() == QStringLiteral("确定"),
          "moving the crop restores the explicit confirmation action");
    check(window.selectedCrop() == beforeKey, "editing leaves active shared crop unchanged until confirm");
    const auto draftLabel = selection->text();
    window.setCaptureAspectRatio({});
    check(selection->text() == draftLabel, "absent RTC update preserves pending manual position");
    window.setCaptureAspectRatio(QSize(0, 0));
    window.setCaptureAspectRatio(QSize(0, 720));
    check(selection->text() == draftLabel, "zero-valued RTC dimensions preserve latest frame and draft");
    window.setCaptureAspectRatio(QSize(1280, 1440));
    check(selection->text() == draftLabel, "equivalent template preserves pending manual position");
    confirm->click();
    check(near(window.selectedCrop().x() - beforeKey.x(), 1.0 / 1920),
          "keyboard step is one original pixel, not thumbnail pixel");
    const auto manualNarrow = window.selectedCrop();
    window.setCaptureAspectRatio(QSize(1000, 800));
    aspect(window.selectedCrop(), QSize(1920, 1080), 5.0 / 4);
    check(manualNarrow.adjusted(-1e-9, -1e-9, 1e-9, 1e-9).contains(window.selectedCrop()),
          "widening template immediately sends aspect-correct subset inside last explicit consent");
    check(selection->text().contains(QStringLiteral("1350 × 1080")) &&
              selection->text().contains(QStringLiteral("待确认")),
          "pending blue frame has native full size even when active consent subset is smaller");
    window.setCaptureAspectRatio(QSize(640, 720));
    check(window.selectedCrop() == manualNarrow, "manual position survives A to B to A without cumulative shrink");
    const auto beforeResolutionChange = window.selectedCrop();
    window.setProgramPreview(preview(QSize(3840, 2160)));
    check(window.selectedCrop() == beforeResolutionChange, "same-aspect Program resize preserves normalized consent");
    key(canvas, Qt::Key_Right);
    confirm->click();
    check(near(window.selectedCrop().x() - beforeResolutionChange.x(), 1.0 / 3840),
          "keyboard follows updated original dimensions rather than stale thumbnail dimensions");
    window.setProgramPreview(preview(QSize(1920, 1080)));
    const auto beforeDrag = window.selectedCrop();
    const auto frame = frameOf(canvas, QSize(1920, 1080));
    const auto center = point(frame, beforeDrag.center());
    mouse(canvas, QEvent::MouseButtonPress, center);
    mouse(canvas, QEvent::MouseMove, center + QPointF(25, 0));
    window.setCaptureAspectRatio(QSize(1280, 1440));
    mouse(canvas, QEvent::MouseButtonRelease, center + QPointF(25, 0));
    check(window.selectedCrop() == beforeDrag && selection->text().contains(QStringLiteral("待确认")),
          "equivalent aspect refresh preserves ongoing fixed-frame drag as draft");
    const auto pendingDrag = selection->text();
    window.setCaptureAspectRatio({});
    check(selection->text() == pendingDrag, "absent update preserves completed drag proposal");
    cancel->click();
    check(selection->text().contains(QStringLiteral("已确认")) && window.selectedCrop() == beforeDrag &&
              !confirm->isEnabled() && confirm->text() == QStringLiteral("已确定"),
          "cancel restores prior approved position");
    mouse(canvas, QEvent::MouseButtonPress, center);
    mouse(canvas, QEvent::MouseMove, center + QPointF(25, 0));
    mouse(canvas, QEvent::MouseButtonRelease, center + QPointF(25, 0));
    confirm->click();
    check(window.selectedCrop().size() == beforeDrag.size() && window.selectedCrop().x() > beforeDrag.x(),
          "mouse dragging repositions fixed size without resizing");
    const auto beforeControlKey = window.selectedCrop();
    key(canvas, Qt::Key_Left, Qt::ControlModifier);
    confirm->click();
    check(window.selectedCrop().size() == beforeControlKey.size(), "Ctrl direction cannot arbitrarily resize native frame");
    key(canvas, Qt::Key_Delete);
    check(!window.selectedCrop().isValid() && !crops.last().isValid() && !invite->isEnabled(),
          "Delete immediately withdraws consent");
    // New context selects native initial vertical dimensions without a prior RTC template.
    session.setContext(11, 7, 123, true);
    window.setProgramPreview(preview(QSize(720, 1280)));
    confirm->click();
    aspect(window.selectedCrop(), QSize(720, 1280), 5.0 / 8);
    check(window.selectedCrop() == QRectF(0, 64.0 / 1280, 1, 1152.0 / 1280),
          "portrait native initial720x1152 is centered at0,64");
    key(canvas, Qt::Key_Down, Qt::ShiftModifier);
    confirm->click();
    check(near(window.selectedCrop().y(), 74.0 / 1280), "portrait fixed frame moves vertically in original pixels");
    window.setProgramPreview(preview(QSize(1080, 1080)));
    check(!window.selectedCrop().isValid() && confirm->isEnabled() && confirm->text() == QStringLiteral("确定"),
          "Program aspect change clears stale approval and restores explicit confirmation");
    confirm->click();
    check(near(window.selectedCrop().width() * 1080, 675) && near(window.selectedCrop().x() * 1080, 202),
          "square Program uses vertical native ratio with integer size and floor centering");
    window.setProgramPreview(preview(QSize(400, 100)));
    confirm->click();
    check(near(window.selectedCrop().height(), 1) && near(window.selectedCrop().width(), 125.0 / 400),
          "ultrawide crop fills height at native horizontal ratio");
    window.setProgramPreview(preview(QSize(100, 400)));
    confirm->click();
    aspect(window.selectedCrop(), QSize(100, 400), 5.0 / 8);
    check(near(window.selectedCrop().width(), 1) && near(window.selectedCrop().height(), .4),
          "ultratall crop fills width at native vertical ratio");
    window.setCaptureAspectRatio(QSize(3, 4));
    aspect(window.selectedCrop(), QSize(100, 400), 3.0 / 4);
    window.setProgramPreview(preview(QSize(1920, 1080)));
    window.setCaptureAspectRatio(QSize(4, 3));
    confirm->click();
    check(selection->text().contains(QStringLiteral("像素")), "selection reports source pixel units");
    const auto beforeExtreme = window.selectedCrop();
    window.setCaptureAspectRatio(QSize(1, 2000000000));
    check(!window.selectedCrop().isValid() && !confirm->isEnabled(),
          "unrepresentable subpixel RTC crop suspends sharing rather than changing authorized bounds");
    window.setCaptureAspectRatio(QSize(4, 3));
    check(window.selectedCrop() == beforeExtreme && !confirm->isEnabled() && confirm->text() == QStringLiteral("已确定"),
          "representable RTC update restores consent after extreme template without permanently killing selection");
    if (!screenshot.isEmpty())
        check(window.grab().save(screenshot), "save screenshot");
    session.setContext(2, 7, 124, true);
    check(!window.selectedCrop().isValid() && uid->text().isEmpty() && !confirm->isEnabled(),
          "context change clears crop, preview, and peer");
    check(requests == 0, "crop editing and runtime setup never issue signaling requests");
    window.hide();
    const int beforeShow = previews;
    window.show();
    QApplication::processEvents();
    check(previews == beforeShow + 1, "reopening asks for fresh preview");
    window.setPreviewError(QStringLiteral("预览失败，请重试"));
    check(!confirm->isEnabled(), "preview failure cannot approve stale content");
    {
        QList<Call> coldCalls;
        VideoLinkSession coldSession([&](const VideoLinkCommand &command, Callback<QJsonObject> done) {
            coldCalls.append({command, std::move(done)});
        });
        coldSession.setContext(20, 7, 123, false);
        coldSession.receive({invitation("cold-first")});
        const auto coldEpoch = coldSession.contextVersion();
        const auto coldInvitation = coldSession.invitationText();
        VideoLinkWindow coldWindow(&coldSession, nullptr);
        coldWindow.show();
        QApplication::processEvents();
        coldWindow.setTransportStatus(false, QStringLiteral("正在准备视频连线组件…"));
        coldWindow.setProgramPreview(preview(QSize(1920, 1080)));
        auto *coldAccept = child<QPushButton>(coldWindow, "videoLinkAccept");
        auto *coldRetry = child<QPushButton>(coldWindow, "videoLinkRuntime");
        child<QPushButton>(coldWindow, "videoLinkCropConfirm")->click();
        int retries = 0;
        QObject::connect(&coldWindow, &VideoLinkWindow::runtimeSetupRequested, &coldWindow, [&] {
            ++retries;
            if (retries == 1) coldWindow.setTransportStatus(false, QStringLiteral("准备失败，请重试。"));
            else {
                coldWindow.setTransportStatus(true, {});
                coldSession.setContext(20, 7, 123, true);
            }
        });
        check(coldSession.phase() == VideoLinkSession::Phase::Incoming && !coldAccept->isEnabled() &&
                  coldRetry->isVisibleTo(&coldWindow), "cold first invitation exposes runtime retry before acceptance");
        coldRetry->click();
        check(retries == 1 && coldRetry->isVisibleTo(&coldWindow) && coldCalls.isEmpty(),
              "failed preparation preserves incoming invitation and retry without signaling");
        coldRetry->click();
        check(retries == 2 && coldAccept->isEnabled() && coldCalls.isEmpty() &&
                  coldSession.contextVersion() == coldEpoch && coldSession.invitationText() == coldInvitation &&
                  coldSession.peerUid() == 8 && coldWindow.selectedMicrophoneUuid().isEmpty(),
              "ready retry wakes explicit acceptance in the same invitation without microphone or automatic Accept");
        coldAccept->click();
        check(coldCalls.size() == 1 && coldCalls.first().command.operation == VideoLinkOp::Accept &&
                  coldCalls.first().command.bizSessionId == "cold-first",
              "only explicit cold invitation acceptance sends the original session identity");
    }
    auto *accept = child<QPushButton>(window, "videoLinkAccept");
    auto *leave = child<QPushButton>(window, "videoLinkLeave");
    int leaves = 0;
    QObject::connect(&session, &VideoLinkSession::leaveRequested, &session, [&] { ++leaves; });
    // Closing the control window never hangs up an established call.
    session.setContext(3, 7, 123, true);
    window.setProgramPreview(preview(QSize(1920, 1080)));
    session.receive({invitation()});
    check(session.canAccept() && !accept->isEnabled(), "accept needs a selection");
    check(accept->isVisibleTo(&window) && !invite->isVisibleTo(&window) &&
              child<QLabel>(window, "videoLinkInvitation")->isVisibleTo(&window),
          "incoming shows acceptance and hides the invite form");
    confirm->click();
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
    window.setMicrophoneInputs({{"connected-a", "Connected mic A"}, {"connected-b", "Connected mic B"}});
    microphone->setCurrentIndex(1);
    microphone->setCurrentIndex(2);
    microphone->setCurrentIndex(0);
    check(window.selectedMicrophoneUuid().isEmpty() && session.phase() == VideoLinkSession::Phase::Connected &&
          microphone->isEnabled(), "microphone may switch and unset while connected without interrupting reception");
    check(!invite->isVisibleTo(&window) && !uid->isVisibleTo(&window) && !accept->isVisibleTo(&window) &&
              !child<QLabel>(window, "videoLinkInvitation")->isVisibleTo(&window),
          "invite form and stale invitation copy are hidden during a call");
    window.setTransportStatus(false, "x");
    check(!runtime->isVisibleTo(&window), "runtime directory cannot change during a call");
    window.setTransportStatus(true, QString());
    const auto connectedConsent = window.selectedCrop();
    window.setCaptureAspectRatio(QSize(640, 720));
    aspect(window.selectedCrop(), QSize(1920, 1080), 8.0 / 9);
    check(session.phase() == VideoLinkSession::Phase::Connected &&
              connectedConsent.adjusted(-1e-9, -1e-9, 1e-9, 1e-9).contains(window.selectedCrop()),
          "running call applies latest RTC framing immediately without losing consent or connection");
    window.setTransportStatus(true, QString());
    check(child<QLabel>(window, "videoLinkPhase")->text() == session.phaseLabel(), "phase text comes from the session");
    window.close();
    QApplication::processEvents();
    check(!window.isVisible() && leaves == 0 && calls.isEmpty() &&
              session.phase() == VideoLinkSession::Phase::Connected,
          "closing the window keeps the call");
    window.setProgramPreview(preview(QSize(1920, 1080)));
    window.show();
    QApplication::processEvents();
    check(previews >= beforeShow + 2 && !confirm->isEnabled(),
          "reopen requests a new preview; hidden frames were not kept");
    leave->click();
    check(leaves == 1 && calls.size() == 1 && calls[0].command.operation == VideoLinkOp::Leave,
          "explicit hangup works");
    calls.takeFirst().done(QJsonObject{});

    for (auto *text : window.findChildren<QLabel *>())
        check(text->textFormat() == Qt::PlainText, "labels are plain text");

    std::puts("PASS: native fixed frame, source metadata, consent, live template updates, portrait, keyboard, runtime "
              "setup");
    return 0;
}
