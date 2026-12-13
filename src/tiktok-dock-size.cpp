#include "tiktok-dock-size.h"

#include <obs-frontend-api.h>
#include <util/config-file.h>
#include <QDockWidget>
#include <QEvent>
#include <QMainWindow>
#include <QScreen>
#include <QTimer>
#include <limits>

namespace {
constexpr auto section = "TikTokDockSizes";

class DockSizeTracker : public QObject {
    QDockWidget* dock_;
    config_t* config_;
    QByteArray widthKey_, heightKey_, dockedKey_, compactKey_;
    QSize saved_;
    QTimer saveTimer_;
    bool tracking_ = false;
    bool dockedFitDone_ = false;
    bool compactWidthPending_ = false;

    void Flush()
    {
        if (!saveTimer_.isActive()) return;
        saveTimer_.stop();
        if (config_) config_save_safe(config_, "tmp", nullptr);
    }

    void FinishCompactFit()
    {
        if (!compactWidthPending_) return;
        compactWidthPending_ = false;
        if (config_) {
            config_set_bool(config_, section, compactKey_.constData(), true);
            saveTimer_.start();
        }
    }

    void RestoreOnShow()
    {
        tracking_ = false;
        QTimer::singleShot(0, this, [this] {
            if (tracking_ || !dock_->isVisible() || dock_->isMinimized() || dock_->isMaximized())
                return;
            dock_->ensurePolished();
            if (!dock_->isFloating()) {
                // OBS saves the docked geometry together with its neighboring docks.
                auto* window = qobject_cast<QMainWindow*>(dock_->parentWidget());
                if ((dockedFitDone_ && !compactWidthPending_) || dock_->visibleRegion().isEmpty() || !window ||
                    window->dockWidgetArea(dock_) == Qt::NoDockWidgetArea)
                    return;
                const QSize available(window->width() * 3 / 5, window->height() * 3 / 5);
                const auto preferred = dock_->sizeHint().boundedTo(available);
                if ((compactWidthPending_ && dock_->width() > preferred.width()) ||
                    (!dockedFitDone_ && dock_->width() < preferred.width()))
                    window->resizeDocks({dock_}, {preferred.width()}, Qt::Horizontal);
                if (!dockedFitDone_ && dock_->height() < preferred.height())
                    window->resizeDocks({dock_}, {preferred.height()}, Qt::Vertical);
                FinishCompactFit();
                dockedFitDone_ = true;
                if (config_) {
                    config_set_bool(config_, section, dockedKey_.constData(), true);
                    saveTimer_.start();
                }
                return;
            }
            auto preferred = saved_.isEmpty() ? dock_->sizeHint() : saved_;
            if (compactWidthPending_ && preferred.width() > dock_->sizeHint().width()) {
                preferred.setWidth(dock_->sizeHint().width());
                if (!saved_.isEmpty()) {
                    saved_.setWidth(preferred.width());
                    if (config_) config_set_int(config_, section, widthKey_.constData(), saved_.width());
                }
            }
            FinishCompactFit();
            if (auto* screen = dock_->screen()) {
                const auto decoration = dock_->frameGeometry().size() - dock_->size();
                const QSize available = screen->availableGeometry().size() - decoration.expandedTo(QSize(0, 0));
                preferred = preferred.boundedTo(available);
            }
            dock_->resize(preferred.expandedTo(dock_->minimumSizeHint()));
            tracking_ = true;
        });
    }

    bool eventFilter(QObject*, QEvent* event) override
    {
        switch (event->type()) {
        case QEvent::Show:
            RestoreOnShow();
            break;
        case QEvent::Hide:
        case QEvent::Close:
            tracking_ = false;
            Flush();
            break;
        case QEvent::Resize:
            if (tracking_ && dock_->isVisible() && dock_->isFloating() && !dock_->isMinimized() &&
                !dock_->isMaximized() && !dock_->size().isEmpty() && saved_ != dock_->size()) {
                saved_ = dock_->size();
                if (config_) {
                    config_set_int(config_, section, widthKey_.constData(), saved_.width());
                    config_set_int(config_, section, heightKey_.constData(), saved_.height());
                    saveTimer_.start();
                }
            }
            break;
        default:
            break;
        }
        return false;
    }

public:
    DockSizeTracker(QDockWidget* dock, config_t* config, bool fitCompactWidth)
        : QObject(dock), dock_(dock), config_(config),
          widthKey_(dock->objectName().toUtf8() + ".Width"), heightKey_(dock->objectName().toUtf8() + ".Height"),
          dockedKey_(dock->objectName().toUtf8() + ".DockedFit"),
          compactKey_(dock->objectName().toUtf8() + ".CompactWidthFit"), compactWidthPending_(fitCompactWidth)
    {
        if (config_) {
            const auto width = config_get_int(config_, section, widthKey_.constData());
            const auto height = config_get_int(config_, section, heightKey_.constData());
            if (width > 0 && height > 0 && width <= std::numeric_limits<int>::max() &&
                height <= std::numeric_limits<int>::max())
                saved_ = QSize(int(width), int(height));
            dockedFitDone_ = config_get_bool(config_, section, dockedKey_.constData());
            compactWidthPending_ = fitCompactWidth && !config_get_bool(config_, section, compactKey_.constData());
        }
        saveTimer_.setSingleShot(true);
        saveTimer_.setInterval(350);
        connect(&saveTimer_, &QTimer::timeout, this, [this] {
            if (config_) config_save_safe(config_, "tmp", nullptr);
        });
        connect(dock, &QDockWidget::topLevelChanged, this, [this](bool) { RestoreOnShow(); });
        connect(dock, &QDockWidget::visibilityChanged, this, [this](bool visible) {
            if (visible && !dock_->isFloating() && (!dockedFitDone_ || compactWidthPending_)) RestoreOnShow();
        });
        dock->installEventFilter(this);
        if (dock->isVisible()) RestoreOnShow();
    }
};
}

void TrackTikTokDockSize(QWidget* content, bool fitCompactWidth)
{
    if (auto* dock = qobject_cast<QDockWidget*>(content->parentWidget()))
        new DockSizeTracker(dock, obs_frontend_get_user_config(), fitCompactWidth);
}

#ifdef TIKTOK_NATIVE_TESTING
void TrackTikTokDockSizeForTest(QDockWidget* dock, config_t* config, bool fitCompactWidth)
{
    new DockSizeTracker(dock, config, fitCompactWidth);
}
#endif
