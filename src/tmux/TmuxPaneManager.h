/*
    SPDX-FileCopyrightText: 2025 Konsole contributors

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#ifndef TMUXPANEMANAGER_H
#define TMUXPANEMANAGER_H

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QTimer>

#include "konsoleprivate_export.h"

namespace Konsole
{

class Session;
class TerminalDisplay;
class TmuxGateway;

struct TmuxPaneModeState {
    QString name;
    int copyCursorX = 0;
    int copyCursorY = 0;
    int scrollPosition = 0;
    bool selectionPresent = false;
    bool selectionActive = false;
    int selectionStartX = 0;
    int selectionStartY = 0;
    int selectionEndX = 0;
    int selectionEndY = 0;
    QString selectionMode;
};

class KONSOLEPRIVATE_EXPORT TmuxPaneManager : public QObject
{
    Q_OBJECT
public:
    explicit TmuxPaneManager(TmuxGateway *gateway, QObject *parent = nullptr);

    void setGateway(TmuxGateway *gateway);

    Session *createPaneSession(int paneId);
    void destroyPaneSession(int paneId);
    void destroyAllPaneSessions();

    void deliverOutput(int paneId, const QByteArray &data);

    void suppressOutput(int paneId);
    void suppressAllOutput();
    void unsuppressOutput(int paneId);
    void completePaneRecovery(int paneId);

    bool hasPane(int paneId) const;
    int paneIdForSession(Session *session) const;
    int paneIdForDisplay(TerminalDisplay *display) const;
    Session *sessionForPane(int paneId) const;
    QList<int> allPaneIds() const;

    void queryPaneTitleInfo();
    void enterCopyMode(int paneId);
    void invalidatePaneMode(int paneId);
    void sendPrefix(int paneId);

Q_SIGNALS:
    void paneViewSizeChanged();
    void paneDirectoriesChanged();
    void copyModeFinished(int paneId);

private:
    struct PaneInput {
        QByteArray data;
        bool prefix = false;
    };

    void sendInput(int paneId, const PaneInput &input);
    void sendPaneTitleQuery();
    void cancelPaneMode(int paneId, const QString &mode);
    void updatePaneMode(int paneId, const TmuxPaneModeState &state);
    void showPaneMode(int paneId, const QString &mode);
    void leaveCopyMode(int paneId, bool cancelServerMode);
    void requestCopyModeRecovery(int paneId);

    QPointer<TmuxGateway> _gateway;
    QMap<int, Session *> _paneToSession;
    QHash<Session *, int> _sessionToPane;
    QTimer _paneTitleQueryTimer;
    bool _paneTitleQueryInFlight = false;
    bool _paneTitleQueryRequested = false;
    quint64 _gatewayEpoch = 0;
    QHash<int, QString> _paneDirectories;
    QSet<int> _suppressedPanes;
    QSet<int> _paneModeKnown;
    QMap<int, quint64> _paneModeEpoch;
    QMap<int, QString> _paneModes;
    QMap<int, TmuxPaneModeState> _paneModeStates;
    QMap<int, QList<PaneInput>> _pendingInput;
    QSet<int> _nativeCopyPanes;
    QSet<int> _serverBackedCopyPanes;
    QSet<int> _copyRecoveryPending;
};

} // namespace Konsole

#endif // TMUXPANEMANAGER_H
