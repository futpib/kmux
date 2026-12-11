/*
    SPDX-FileCopyrightText: 2026 Konsole contributors

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "TmuxTreeSwitcher.h"

#include "TmuxController.h"
#include "TmuxTreeModel.h"

#include "ViewManager.h"
#include "terminalDisplay/TerminalDisplay.h"
#include "widgets/ViewContainer.h"
#include "widgets/ViewSplitter.h"

#include <KFuzzyMatcher>
#include <KLocalizedString>

#include <QApplication>
#include <QKeyEvent>
#include <QLineEdit>
#include <QPointer>
#include <QSortFilterProxyModel>
#include <QStyle>
#include <QTreeView>
#include <QVBoxLayout>

namespace Konsole
{

namespace
{

class FuzzyFilterProxy : public QSortFilterProxyModel
{
public:
    explicit FuzzyFilterProxy(QObject *parent = nullptr)
        : QSortFilterProxyModel(parent)
    {
        setRecursiveFilteringEnabled(true);
    }

    void setPattern(const QString &p)
    {
        beginResetModel();
        _pattern = p;
        endResetModel();
    }

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override
    {
        if (_pattern.isEmpty()) {
            return true;
        }
        QModelIndex idx = sourceModel()->index(sourceRow, 0, sourceParent);
        const QString name = idx.data(Qt::DisplayRole).toString();
        KFuzzyMatcher::Result r = KFuzzyMatcher::match(_pattern, name);
        if (auto *m = qobject_cast<TmuxTreeModel *>(sourceModel())) {
            m->setScore(idx, r.matched ? r.score : 0);
        }
        return r.matched;
    }

private:
    QString _pattern;
};

} // anonymous namespace

TmuxTreeSwitcher::TmuxTreeSwitcher(ViewManager *viewManager, TmuxController *controller, InitialMode mode)
    : QFrame(viewManager->activeContainer()->window())
    , _viewManager(viewManager)
    , _controller(controller)
    , _initialMode(mode)
{
    setFrameStyle(QFrame::StyledPanel | QFrame::Sunken);
    setProperty("_breeze_force_frame", true);

    // The active TerminalDisplay can regain focus while the switcher remains
    // visible when an external tmux client changes the shared active window.
    // Filter at application scope so Escape is still owned by this drawer and
    // cannot reach the pane behind it. eventFilter scopes this to our top-level
    // window; other kmux windows and applications are unaffected.
    qApp->installEventFilter(this);

    if (_controller) {
        connect(_controller, &QObject::destroyed, this, [this]() {
            closeSwitcher(false);
        });
        connect(_controller, &TmuxController::detached, this, [this]() {
            closeSwitcher(false);
        });
    }

    auto *layout = new QVBoxLayout();
    layout->setSpacing(0);
    layout->setContentsMargins(QMargins());
    setLayout(layout);

    _inputLine = new QLineEdit(this);
    _inputLine->setClearButtonEnabled(true);
    _inputLine->addAction(QIcon::fromTheme(QStringLiteral("search")), QLineEdit::LeadingPosition);
    _inputLine->setTextMargins(QMargins() + style()->pixelMetric(QStyle::PM_ButtonMargin));
    _inputLine->setPlaceholderText(i18nc("@label:textbox", "Search..."));
    _inputLine->setFont(QApplication::font());
    _inputLine->setFrame(false);
    setFocusProxy(_inputLine);
    layout->addWidget(_inputLine);

    _treeView = new QTreeView(this);
    _treeView->setHeaderHidden(true);
    _treeView->setRootIsDecorated(true);
    _treeView->setUniformRowHeights(true);
    _treeView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    _treeView->setProperty("_breeze_borders_sides", QVariant::fromValue(QFlags(Qt::TopEdge)));
    layout->addWidget(_treeView, 1);

    _model = new TmuxTreeModel(this);
    _proxyModel = new FuzzyFilterProxy(this);
    _proxyModel->setSourceModel(_model);
    _treeView->setModel(_proxyModel);
    applyInitialExpansion();

    connect(_inputLine, &QLineEdit::returnPressed, this, &TmuxTreeSwitcher::activateCurrent);
    connect(_treeView, &QTreeView::activated, this, &TmuxTreeSwitcher::activateCurrent);
    connect(_treeView, &QTreeView::clicked, this, [this](const QModelIndex &idx) {
        _treeView->setCurrentIndex(idx);
    });

    connect(_inputLine, &QLineEdit::textChanged, this, [this](const QString &text) {
        static_cast<FuzzyFilterProxy *>(_proxyModel)->setPattern(text);
        // A non-empty search expands everything so matches deeper in the tree
        // are visible; clearing the filter restores the initial depth.
        if (text.isEmpty()) {
            applyInitialExpansion();
        } else {
            _treeView->expandAll();
        }
        reselectFirst();
    });

    setHidden(true);
    updateState();
}

void TmuxTreeSwitcher::updateState()
{
    if (!_controller) {
        closeSwitcher(false);
        return;
    }
    // Query tmux for all sessions/windows/panes across the whole server.
    QPointer<TmuxTreeSwitcher> self(this);
    _controller->queryTree([self](QList<TmuxController::SessionDescriptor> sessions, QString hostShort) {
        if (!self) {
            return;
        }
        self->_model->setData(sessions, hostShort);
        if (self->_inputLine->text().isEmpty()) {
            self->applyInitialExpansion();
        } else {
            self->_treeView->expandAll();
        }
        self->reselectFirst();
    });

    updateViewGeometry();
    show();
    raise();
    setFocus();
}

void TmuxTreeSwitcher::closeSwitcher(bool restoreTerminalFocus)
{
    qApp->removeEventFilter(this);
    hide();
    if (restoreTerminalFocus && _viewManager) {
        if (auto *container = _viewManager->activeContainer()) {
            if (auto *splitter = container->activeViewSplitter()) {
                if (auto *display = splitter->activeTerminalDisplay()) {
                    display->setFocus(Qt::OtherFocusReason);
                }
            }
        }
    }
    deleteLater();
}

void TmuxTreeSwitcher::applyInitialExpansion()
{
    switch (_initialMode) {
    case InitialMode::Panes:
        _treeView->expandAll();
        break;
    case InitialMode::Windows: {
        // Expand just the top-level session rows so windows are visible; panes
        // stay collapsed until the user drills into a specific window.
        _treeView->collapseAll();
        QAbstractItemModel *m = _treeView->model();
        if (m) {
            for (int i = 0; i < m->rowCount(); ++i) {
                _treeView->setExpanded(m->index(i, 0), true);
            }
        }
        break;
    }
    case InitialMode::Sessions:
        _treeView->collapseAll();
        break;
    }
}

void TmuxTreeSwitcher::reselectFirst()
{
    // Preselect the active row at the depth the user is meant to navigate
    // first — for Sessions mode the active session, for Windows the active
    // window, for Panes the active pane. Picking a deeper row would misdirect
    // arrow keys, but worse, QTreeView::scrollTo() auto-expands every ancestor
    // of the current index, which would silently undo the
    // applyInitialExpansion() collapse we just ran.
    const int targetType = [this] {
        switch (_initialMode) {
        case InitialMode::Sessions:
            return int(TmuxTreeModel::SessionNode);
        case InitialMode::Windows:
            return int(TmuxTreeModel::WindowNode);
        case InitialMode::Panes:
            return int(TmuxTreeModel::PaneNode);
        }
        Q_UNREACHABLE();
    }();
    auto *m = _proxyModel;
    std::function<QModelIndex(const QModelIndex &, bool)> findActive = [&](const QModelIndex &parent, bool ancestorsActive) -> QModelIndex {
        int rows = m->rowCount(parent);
        for (int i = 0; i < rows; ++i) {
            QModelIndex idx = m->index(i, 0, parent);
            bool thisActive = idx.data(TmuxTreeModel::IsActiveRole).toBool();
            bool chainActive = ancestorsActive && thisActive;
            int type = idx.data(TmuxTreeModel::NodeTypeRole).toInt();
            if (chainActive && type == targetType) {
                return idx;
            }
            QModelIndex child = findActive(idx, chainActive);
            if (child.isValid())
                return child;
        }
        return {};
    };
    QModelIndex target = findActive({}, true);
    if (!target.isValid() && m->rowCount() > 0) {
        // Fallback: first row at the target depth.
        target = m->index(0, 0);
        while (target.isValid() && target.data(TmuxTreeModel::NodeTypeRole).toInt() != targetType && m->rowCount(target) > 0) {
            target = m->index(0, 0, target);
        }
    }
    if (target.isValid()) {
        _treeView->setCurrentIndex(target);
    }
}

void TmuxTreeSwitcher::activateCurrent()
{
    QModelIndex idx = _treeView->currentIndex();
    if (!idx.isValid() || !_controller) {
        closeSwitcher(true);
        return;
    }
    int type = idx.data(TmuxTreeModel::NodeTypeRole).toInt();
    int id = idx.data(TmuxTreeModel::IdRole).toInt();

    bool willSwitch = false;
    // For a pane/window/session in a different session than the current one,
    // we need switch-client first; tmux will re-initialize the controller.
    if (type == TmuxTreeModel::SessionNode) {
        if (id != _controller->sessionId()) {
            _controller->requestSwitchSession(id);
            willSwitch = true;
        }
    } else {
        // Find which session this item belongs to
        QModelIndex sessionIdx = idx;
        while (sessionIdx.isValid() && sessionIdx.data(TmuxTreeModel::NodeTypeRole).toInt() != TmuxTreeModel::SessionNode) {
            sessionIdx = sessionIdx.parent();
        }
        int targetSessionId = sessionIdx.isValid() ? sessionIdx.data(TmuxTreeModel::IdRole).toInt() : _controller->sessionId();

        if (targetSessionId != _controller->sessionId()) {
            // Switch session first, then select the target
            _controller->requestSwitchSession(targetSessionId);
            willSwitch = true;
        }
        if (type == TmuxTreeModel::WindowNode) {
            _controller->requestSelectWindow(id);
            willSwitch = true;
        } else if (type == TmuxTreeModel::PaneNode) {
            // Walk up to find the parent window and select it first —
            // select-pane only works within the active window.
            QModelIndex windowIdx = idx.parent();
            if (windowIdx.isValid() && windowIdx.data(TmuxTreeModel::NodeTypeRole).toInt() == TmuxTreeModel::WindowNode) {
                int windowId = windowIdx.data(TmuxTreeModel::IdRole).toInt();
                _controller->requestSelectWindow(windowId);
            }
            _controller->requestSelectPane(id);
            willSwitch = true;
        }
    }

    // Restore focus if the user re-selected the already-active session (no
    // tmux notification will arrive to refocus the pane). When switching, skip
    // refocusing the old pane so tmux's focus notification wins cleanly.
    closeSwitcher(!willSwitch);
}

bool TmuxTreeSwitcher::eventFilter(QObject *obj, QEvent *event)
{
    const QEvent::Type type = event->type();

    // Escape closes a visible switcher even if a tmux-driven tab change moved
    // focus to a TerminalDisplay behind it. Consume ShortcutOverride as well as
    // KeyPress so neither a window shortcut nor the focused terminal can act on
    // the same physical key.
    if (type == QEvent::KeyPress || type == QEvent::ShortcutOverride) {
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        auto *eventWidget = qobject_cast<QWidget *>(obj);
        if (keyEvent->key() == Qt::Key_Escape && eventWidget != nullptr && eventWidget->window() == window()) {
            event->accept();
            if (type == QEvent::KeyPress) {
                closeSwitcher(true);
            }
            return true;
        }
        if (obj == _inputLine) {
            const bool forward = (keyEvent->key() == Qt::Key_Up) || (keyEvent->key() == Qt::Key_Down) || (keyEvent->key() == Qt::Key_PageUp)
                || (keyEvent->key() == Qt::Key_PageDown) || (keyEvent->key() == Qt::Key_Left) || (keyEvent->key() == Qt::Key_Right);
            if (forward) {
                QCoreApplication::sendEvent(_treeView, event);
                return true;
            }
        } else if (obj == _treeView) {
            const bool backToInput = (keyEvent->key() != Qt::Key_Up) && (keyEvent->key() != Qt::Key_Down) && (keyEvent->key() != Qt::Key_PageUp)
                && (keyEvent->key() != Qt::Key_PageDown) && (keyEvent->key() != Qt::Key_Tab) && (keyEvent->key() != Qt::Key_Backtab)
                && (keyEvent->key() != Qt::Key_Left) && (keyEvent->key() != Qt::Key_Right) && (keyEvent->key() != Qt::Key_Return)
                && (keyEvent->key() != Qt::Key_Enter);
            if (backToInput) {
                QCoreApplication::sendEvent(_inputLine, event);
                return true;
            }
        }
    }

    if (type == QEvent::FocusOut && (obj == _inputLine || obj == _treeView || obj == window())) {
        auto *focusEvent = static_cast<QFocusEvent *>(event);
        // Programmatic focus changes (e.g. TmuxController::focusPane refocusing
        // the active pane after a %layout-change) use Qt::OtherFocusReason and
        // must not dismiss the switcher — otherwise a stray tmux notification
        // tears the popup down underneath the user mid-navigation.
        if (focusEvent->reason() == Qt::OtherFocusReason) {
            return QWidget::eventFilter(obj, event);
        }
        // Defer the close decision to the next event-loop spin so we query the
        // *settled* focus target, not the transient state mid-transition.
        // Checking hasFocus() synchronously on our children races Qt's focus
        // chain: during a transition between e.g. _inputLine and _treeView,
        // neither reports focus for a brief window, which would otherwise tear
        // the switcher down while focus is still landing inside it.
        QPointer<TmuxTreeSwitcher> self(this);
        QMetaObject::invokeMethod(
            this,
            [self]() {
                if (!self) {
                    return;
                }
                QWidget *focused = QApplication::focusWidget();
                if (focused && (focused == self.data() || self->isAncestorOf(focused))) {
                    return;
                }
                self->hide();
                self->deleteLater();
            },
            Qt::QueuedConnection);
    }

    if (window() == obj && type == QEvent::Resize) {
        updateViewGeometry();
    }
    return QWidget::eventFilter(obj, event);
}

void TmuxTreeSwitcher::updateViewGeometry()
{
    QRect boundingRect = window()->contentsRect();
    constexpr int minWidth = 250;
    constexpr int minHeight = 300;
    const int maxWidth = boundingRect.width();
    const int maxHeight = boundingRect.height();
    const int preferredWidth = maxWidth / 3;
    const int preferredHeight = maxHeight / 2;
    const QSize size{qMin(maxWidth, qMax(preferredWidth, minWidth)), qMin(maxHeight, qMax(preferredHeight, minHeight))};
    setFixedSize(size);

    // Center horizontally, place near the top of the content area
    int x = (boundingRect.width() - size.width()) / 2;
    int y = boundingRect.top() + 40;
    move(x, y);
}

} // namespace Konsole

#include "moc_TmuxTreeSwitcher.cpp"
