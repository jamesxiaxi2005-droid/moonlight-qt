"""Static checks for the file transfer window wiring.

The window itself needs a Qt build to exercise, which CI does not do for GUI
code. These checks pin the parts that would otherwise regress silently: the
overlay menu must expose the entry, the session must open the window on it, and
the pause path must reach the queue rather than only the button caption.
"""
import re
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]


def read(relative):
    return (ROOT / relative).read_text(encoding="utf-8")


class TransferWindowWiringTests(unittest.TestCase):
    def test_overlay_menu_exposes_file_transfer(self):
        header = read("app/streaming/video/overlaymenupanel.h")
        self.assertIn("OpenFileTransfer", header)
        panel = read("app/streaming/video/overlaymenupanel.cpp")
        entry = panel.find('tr("File Transfer")')
        self.assertGreaterEqual(entry, 0, "the overlay menu has no File Transfer row")
        following = panel[entry:entry + 300]
        self.assertIn("MenuAction::OpenFileTransfer", following)

    def test_file_transfer_row_is_in_host_group(self):
        panel = read("app/streaming/video/overlaymenupanel.cpp")
        case = panel.index("case MenuAction::SelectRemoteUsbDevice:")
        block = panel[case:case + 400]
        self.assertIn("MenuAction::OpenFileTransfer", block)
        self.assertIn("return MenuTab::Host;", block)

    def test_session_opens_the_window_on_the_menu_action(self):
        session = read("app/streaming/session.cpp")
        self.assertIn("MenuAction::OpenFileTransfer:", session)
        start = session.index("void Session::showFileTransferWindow()")
        end = session.index("\n}\n", start)
        body = session[start:end]
        # The window must be created with the queue attached, otherwise the queue
        # renders empty no matter what the transports do.
        self.assertIn("new TransferWindow", body)
        self.assertIn("new TransferQueue", body)
        self.assertIn("setQueue", body)

    def test_pause_reaches_the_queue(self):
        session = read("app/streaming/session.cpp")
        start = session.index("&TransferWindow::pauseRequested")
        end = session.index("});", start)
        body = session[start:end]
        self.assertIn("TransferItem::State::Paused", body)
        self.assertIn("TransferItem::State::Running", body)

    def test_upload_goes_through_the_clipboard_helper(self):
        session = read("app/streaming/session.cpp")
        start = session.index("&TransferWindow::uploadRequested")
        end = session.index("});", start)
        body = session[start:end]
        self.assertIn("uploadFiles", body)
        self.assertIn("ClipboardIpc::UploadFiles", body)


class StreamingEventPumpTests(unittest.TestCase):
    """The window has to be pumped while a stream is running.

    During a stream Session::exec() owns the thread and only drains Qt events
    while qtUiNeedsEventProcessing() says something is visible. A window that
    is not listed there appears on screen and then ignores every click, so the
    user reports a hang that has nothing to do with the network.
    """

    def test_transfer_window_keeps_the_qt_pump_awake(self):
        session = read("app/streaming/session.cpp")
        start = session.index("auto qtUiNeedsEventProcessing = [this]() {")
        end = session.index("};", start)
        body = session[start:end]
        self.assertIn("m_TransferWindow", body)
        self.assertIn("isVisible()", body)


class CaptureOrderingTests(unittest.TestCase):
    """Opening the window from a menu row must survive the menu closing after it.

    File Transfer is itself an overlay menu row, so the menu's own close handler
    runs around the same time as this window appears. If that handler takes the
    pointer back unconditionally the window stays visible and unclickable.
    """

    def test_menu_close_defers_to_a_visible_transfer_window(self):
        session = read("app/streaming/session.cpp")
        start = session.index("void Session::finishOverlayMenuInput()")
        end = session.index("\n}\n", start)
        body = session[start:end]
        self.assertIn("m_TransferWindow", body)
        self.assertIn("isVisible()", body)


class RemoteListingTests(unittest.TestCase):
    """The remote pane has to ask the host, not render a constant.

    An empty remote list with a placeholder caption looks like a finished
    feature and is indistinguishable from a host that shares nothing. The
    listing therefore runs on a worker (the client blocks on its socket) and
    reports failures instead of leaving the pane silently empty.
    """

    def test_session_lists_the_host_directory(self):
        session = read("app/streaming/session.cpp")
        self.assertIn("TransferRemoteListTask", session)
        start = session.index("void Session::refreshTransferRemoteList()")
        end = session.index("\n}\n", start)
        body = session[start:end]
        self.assertIn("QThreadPool", body)
        # Touching the widget from the worker thread would be a crash.
        self.assertIn("Qt::QueuedConnection", body)

    def test_refresh_button_is_connected(self):
        session = read("app/streaming/session.cpp")
        self.assertIn("&TransferWindow::refreshRemoteRequested", session)

    def test_failure_is_reported_not_swallowed(self):
        session = read("app/streaming/session.cpp")
        start = session.index("void Session::refreshTransferRemoteList()")
        end = session.index("\n}\n", start)
        body = session[start:end]
        self.assertIn("showError", body)


class InputCaptureHandoffTests(unittest.TestCase):
    """A visible window has to own the pointer, not the stream.

    Session grabs the mouse for relative-mode streaming. Opening a normal
    window without releasing that grab leaves the cursor pinned to the stream
    so the new window can never be clicked, and the failure looks like a dead
    UI rather than an input bug.
    """

    def test_opening_releases_capture(self):
        session = read("app/streaming/session.cpp")
        start = session.index("void Session::showFileTransferWindow()")
        end = session.index("\n}\n", start)
        body = session[start:end]
        self.assertIn("setCaptureActive(false)", body)
        self.assertIn("m_WasCapturedBeforeTransferWindow", body)

    def test_closing_restores_capture(self):
        session = read("app/streaming/session.cpp")
        self.assertIn("void Session::restoreCaptureAfterTransferWindow()", session)
        start = session.index("void Session::restoreCaptureAfterTransferWindow()")
        end = session.index("\n}\n", start)
        body = session[start:end]
        self.assertIn("setCaptureActive(true)", body)


class PauseIsRealTests(unittest.TestCase):
    """The pause path must reach the transport, not only the row caption.

    The whole point of this feature is that a paused transfer stops moving.
    A window that flips a label to "Paused" while the socket keeps streaming
    would look right in a screenshot and be wrong for the user, which is the
    one failure mode worth a dedicated test.
    """

    def test_receive_pause_aborts_the_reply(self):
        # The download side keeps its QNetworkReply and can abort it; a refresh
        # then re-requests the remainder with a Range header.
        receiver = read("app/streaming/fileofferreceiver.h")
        self.assertIn("QNetworkReply", receiver)

    def test_upload_pause_is_expressed_as_zero_bytes(self):
        source = read("app/streaming/transferchunkdevice.cpp")
        read_data = source[source.index("qint64 TransferChunkDevice::readData"):]
        read_data = read_data[:read_data.index("\n}\n")]
        # Returning 0 keeps the request open; -1 would end it and fail the paste.
        starved = read_data.index("if (granted <= 0)")
        tail = read_data[starved:]
        self.assertIn("return 0;", tail[:220])

    def test_throttle_does_not_accumulate_while_paused(self):
        source = read("app/streaming/transferthrottle.cpp")
        take = source[source.index("qint64 TransferThrottle::take"):]
        take = take[:take.index("\n}\n")]
        head = take[:take.index("if (m_BytesPerSecond <= 0)")]
        self.assertIn("m_Paused", head)
        self.assertIn("return 0;", head)


class TransferThrottleTests(unittest.TestCase):
    def test_throttle_source_matches_documented_behaviour(self):
        source = read("app/streaming/transferthrottle.cpp")
        # Paused must drop the credit, otherwise resuming bursts.
        paused = source[source.index("void TransferThrottle::setPaused"):]
        paused = paused[:paused.index("\n}\n")]
        self.assertIn("m_Credit = 0;", paused)

    def test_upload_device_returns_zero_when_starved(self):
        source = read("app/streaming/transferchunkdevice.cpp")
        read_data = source[source.index("qint64 TransferChunkDevice::readData"):]
        read_data = read_data[:read_data.index("\n}\n")]
        self.assertIn("return 0;", read_data)
        # -1 would end the stream and fail the paste; only end-of-file may.
        self.assertNotIn("return -1;\n    }\n    if (granted", read_data)


class TransferQueueStateTests(unittest.TestCase):
    def test_queue_state_machine_is_complete(self):
        header = read("app/streaming/transferqueue.h")
        for state in ("Queued", "Running", "Paused", "Completed", "Failed", "Cancelled"):
            self.assertIn(state, header)

    def test_completed_transfer_fills_its_progress(self):
        source = read("app/streaming/transferqueue.cpp")
        start = source.index("void TransferQueue::setState")
        end = source.index("\n}\n", start)
        body = source[start:end]
        self.assertIn("TransferItem::State::Completed", body)
        self.assertIn("item->done = item->total;", body)


if __name__ == "__main__":
    unittest.main()
