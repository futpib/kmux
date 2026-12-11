/*
    SPDX-FileCopyrightText: 2025 Konsole contributors

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#ifndef TMUXINTEGRATIONTEST_H
#define TMUXINTEGRATIONTEST_H

#include <QObject>
#include <QTemporaryDir>

namespace Konsole
{
class TmuxIntegrationTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    // Per-test teardown: sweep any leftover top-level MainWindows so later
    // tests relying on findOtherMainWindow() (to discover a freshly-detached
    // or newly-opened kmux window) don't pick up a stale one from a prior
    // test that intentionally leaked its Application. Qt Test runs init()/
    // cleanup() automatically around each test slot.
    void cleanup();
    void testTmuxControlModeExitCleanup();
    void testClosePaneTabThenGatewayTab();
    void testTmuxControlModeAttach();
    void testTmuxTwoPaneSplitAttach();
    void testWorkspaceSaveBeforeTmuxHandshake();
    void testWorkspaceRestoreAfterTmuxServerLoss();
    void testTmuxAttachContentRecovery();
    void testKittyKeyboardStateSurvivesFreshAttach();
    void testKittyKeyboardStateSurvivesFreshAttachWithBlankScreen();
    void testKittyKeyboardPreservesScrollCommands();
    void testTmuxAttachComplexPromptRecovery();
    void testTmuxAttachAlternateScreenRecovery();
    void testTmuxAttachPrimaryScreenRowAlignment();
    void testTmuxPauseResumeRoundTrip();
    void testTmuxPauseResumeRoundTripTui();
    void testSplitterResizePropagatedToTmux();
    void testTmuxPaneTitleInfo();
    void testManyPaneMetadataAndResize_data();
    void testManyPaneMetadataAndResize();
    void testMetadataChangesAfterIdle();
    void testDeepLayoutResize_data();
    void testDeepLayoutResize();
    void testHiddenPaneRendering_data();
    void testHiddenPaneRendering();
    void testHistoryRecoveryLimits_data();
    void testHistoryRecoveryLimits();
    void testDetachedPaneOutputLifecycle();
    void testMainWindowTitleReflectsTmuxPane();
    void testCustomTabTitleSurvivesTabSwitch_data();
    void testCustomTabTitleSurvivesTabSwitch();
    void testSshInsideTmuxResolvesUserAndHost();
    void testWindowNameWithSpaces();
    void testSplitPaneFocusesNewPane();
    void testSplitPaneFocusesNewPaneComplexLayout();
    void testSplitPaneFocusesNewPaneNestedLayout();
    void testResizePropagatedToPty();
    void testNestedResizePropagatedToPty();
    void testTopLevelResizeWithNestedChild();
    void testNestedResizeSurvivesFocusCycle();
    void testForcedSizeFromSmallerClient();
    void testForcedSizeFromSmallerClientMultiPane();
    void testClearScrollbackSyncToTmux();
    void testClearScrollbackAndResetSyncToTmux();
    void testTmuxZoomFromKonsole();
    void testTmuxZoomFromTmux();
    void testTmuxZoomSurvivesLayoutChanges();
    void testCtrlShiftEBoundToTmuxZoom();
    void testTmuxZoomReflectedAsKonsoleMaximize();
    void testTmuxPrefixPaletteDetach();
    void testTmuxPrefixPaletteNextWindow();
    void testTmuxPrefixPaletteRowClickTriggersBinding();
    void testTmuxPrefixPaletteChooseTreeWindow();
    void testTmuxPrefixPaletteChooseTreeSessionShowsCollapsedSessions();
    void testTmuxPrefixPaletteShowsActionLabelForChooseTree();
    void testTmuxPrefixPaletteSendsLiteralPrefixToPane();
    void testTmuxPrefixPaletteIgnoresBackgroundPaneSelection();
    void testTmuxPrefixPaletteSendsLiteralPrefixToTuiPane();
    void testTmuxPrefixPaletteSendsLiteralPrefixWhenSecondPressLosesCtrl();
    void testTmuxPrefixPaletteCbCbLostWhenUnfocused();
    void testControlClientCopyModeDoesNotCaptureControlProtocol();
    void testTmuxPrefixCopyModeUsesNativeSelection();
    void testExternalTmuxChooseTreeEscapeClosesMode();
    void testTreeSwitcherEscapeAfterExternalWindowSwitchDoesNotReachPane();
    void testRshSilentHangShowsUnresponsiveBanner();
    void testBreakPane();
    void testSplitPaneInheritsWorkingDirectory();
    void testNewWindowInheritsWorkingDirectory();
    void testOscColorQueryNotLeakedAsKeystrokes();
    void testCyrillicInputPreservesUtf8();
    void testTmuxAttachNoSessions();
    void testAttachMultipleWindows();
    void testNewWindowCreatesTab();
    void testBackgroundNewWindowFocusesNewTab();
    void testTmuxInsertedWindowUsesIndexOrder();
    void testTmuxWindowReorderMovesTabs();
    void testTabReorderMovesTmuxWindows();
    void testCloseWindowFromTmuxRemovesTab();
    void testCloseWindowTabFromKonsole();
    void testRenameWindowFromTmuxUpdatesTab();
    void testSwapPaneFromTmux();
    void testSwapPaneFromKonsole();
    void testMovePaneFromTmux();
    void testMovePaneFromKonsole();
    void testMovePaneFromTwoToOneFromTmux();
    void testMovePaneFromTwoToOneFromKonsole();
    void testFractalSplitDownRight8();
    void testFourEqualPanesTopRightFocused();
    void testSplitShortcutFocusInitialSplitAgain();
    void testNewTabFromTmuxPaneRespectsConfiguredPlacement_data();
    void testNewTabFromTmuxPaneRespectsConfiguredPlacement();
    void testNewMainWindowFromTmuxPane();
    void testNewMainWindowFromTmuxPaneRegistersPlugins();
    void testRemoteConnectionRequestOpensTmuxWindow();
    void testNewMainWindowFromTmuxPaneSplitsTabs();
    void testDetachViewBreaksPane();
    void testDetachTabFromTmuxCreatesNewKmuxWindow();
    void testDetachTabFromTmuxViaContainerSignal();
    void testMergeTabBackFromTmux();
    void testMergeTabBackPicksWindowWithMostTabs();
    void testMergeTabBackPreservesPaneContent();
    void testDetachFromTmuxAction();
    void testNewTmuxSessionAction();
    void testNewTmuxSessionThenSplitPane();
    void testTreeSwitcherActivePreselected();
    void testTreeSwitcherSwitchesPaneSameWindow();
    void testTreeSwitcherSwitchesPaneDifferentWindow();
    void testTreeSwitcherSwitchesWindow();
    void testTreeSwitcherEscapeClosesNoChange();
    void testTreeSwitcherFuzzyFilter();
    void testTreeSwitcherSwitchesSession();
    void testTreeSwitcherSwitchesSessionWithTwoPanes();
    void testTreeSwitcherStaleSessionIsNoop();
    void testTreeSwitcherActivatePaneAlreadyActiveIsNoop();
    void testTreeSwitcherActivateCurrentWindowIsNoop();
    void testTreeSwitcherActivateCurrentSessionIsNoop();
    void testClosePaneFromSessionControllerConfirmed();
    void testClosePaneFromSessionControllerCancelled();
    void testCloseTabFromContainerConfirmed();
    void testTabTextPreservesEmojiOverMockRshStrippingLocale();
    void testTransportDeathAutoReconnects();
    void testRecoveredRowsMatchTmuxAcrossReconnect();
    void testRecoveredRowsMatchTmuxAfterRetry();
    void testUnresponsiveBannerRetryReconnects();
    void testKillSessionDoesNotInventNewSession();
    void testDetachedWindowReconnectKeepsShowOnlyWindow();
    void testSiblingWindowUnaffectedByReconnect();
    void testNamelessLaunchReconnectsViaLearnedSessionName();
    void testReconnectBannerHintsTtyPassword();
    void testColdRestoreSixPanesAndDashWindowName();
    void testPrefixPaletteShiftKeysAndEscapedBindings();
    void testRshProcessUnregistersVirtualSession();

private:
    QTemporaryDir m_tmuxTmpDir;
};

}

#endif // TMUXINTEGRATIONTEST_H
