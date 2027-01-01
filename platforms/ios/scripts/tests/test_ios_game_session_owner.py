"""The game lifecycle lives in GameSession. AppState keeps the screen, chrome and hinge."""

import unittest

from ios_source import RUNTIME_DIR, block, read, swift, without_comments


APP_STATE = swift("AppState.swift")
SESSION = swift("GameSession.swift")
LIFECYCLE = ("runningGameName", "func bootGame(", "func bootBIOSOnly(", "func stopGame(",
             "func shutdownAndBoot(", "func resetCurrentVM(", "func returnToMenu(",
             "func returnToGame(", "ARMSX2iOSVMDidShutdown")


class GameSessionOwnsTheLifecycle(unittest.TestCase):
    """AppState held the running game, boot, stop and restart beside the screen state."""

    @classmethod
    def setUpClass(cls):
        cls.state = without_comments(read(APP_STATE))
        cls.session = without_comments(read(SESSION))

    def test_app_state_holds_none_of_it(self):
        for needle in LIFECYCLE:
            with self.subTest(needle=needle):
                self.assertNotIn(needle, self.state)
                self.assertIn(needle, self.session)

    def test_app_state_never_reaches_the_session(self):
        """The session calls AppState to change the screen, never the other way."""
        self.assertNotIn("GameSession", self.state)


class StopInTheLibrary(unittest.TestCase):
    def test_the_game_stops_before_the_card_leaves(self):
        """A game opened while the card was leaving cancelled the stop."""
        launch = without_comments(read(swift("GameLibraryControllerCoordinator+Launch.swift")))
        stop, leaving = block(launch, "func scheduleStopRunningGame(").split("nowRunningRemovalResetTask = Task {")
        self.assertIn("session.stopGame()", stop)
        self.assertNotIn("session.stopGame()", leaving)


class TheGameSwitchesTheConsoleOff(unittest.TestCase):
    def test_it_ends_like_a_stop(self):
        host = without_comments(read(RUNTIME_DIR / "HostImpls.mm"))
        self.assertIn("[ARMSX2Bridge requestVMStop]", block(host, "void RequestVMShutdown("))


if __name__ == "__main__":
    unittest.main()
