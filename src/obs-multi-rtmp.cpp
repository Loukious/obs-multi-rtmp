#include "tiktok-mobile-output.h"
#include "pch.h"

#include <list>
#include <regex>
#include <filesystem>
#include <unordered_map>
#include <QHeaderView>
#include <QLocale>
#include <QPointer>
#include <QScreen>
#include <QScrollBar>
#include <QStatusBar>
#include <QTableWidget>
#include <QToolButton>

#include "push-widget.h"
#include "edit-targets-dialog.h"
#include "plugin-support.h"

#include "output-config.h"
#include "primary-output.h"
#include "primary-settings.h"
#include "streaming-video-encoder.h"
#include "tiktok-chat-dock.h"
#include "tiktok-stats-dock.h"
#include "tiktok-native/rapidapi_quota.hpp"
#include "tiktok-native/client_versions.hpp"
#include "tiktok-native/sdk_session_store.hpp"
#include "tiktok-safety.h"

#ifdef _WIN32
#include <Windows.h>
#endif

#define ConfigSection "obs-multi-rtmp"

static class GlobalServiceImpl : public GlobalService
{
public:
    bool RunInUIThread(std::function<void()> task) override {
        if (uiThread_ == nullptr)
            return false;
        QMetaObject::invokeMethod(uiThread_, [func = std::move(task)]() {
            func();
        });
        return true;
    }

    QThread* uiThread_ = nullptr;
} s_service;


GlobalService& GetGlobalService() {
    return s_service;
}


class OutputsListWidget : public QListWidget
{
public:
    using QListWidget::QListWidget;

    QSize sizeHint() const override
    {
        QSize hint = QListWidget::sizeHint();
        const int targetWidth = sizeHintForColumn(0) + frameWidth() * 2;
        hint.setWidth((std::max)(hint.width(), targetWidth));
        hint.setHeight(ContentHeight());
        return hint;
    }

    QSize minimumSizeHint() const override
    {
        QSize hint = QListWidget::minimumSizeHint();
        hint.setHeight(ContentHeight());
        for (int row = 0; row < count(); ++row) {
            if (auto widget = itemWidget(item(row)))
                hint.setWidth((std::max)(hint.width(), widget->minimumSizeHint().width() + frameWidth() * 2));
        }
        return hint;
    }

protected:
    bool eventFilter(QObject *obj, QEvent *event) override
    {
        // Item widgets resize themselves to the item rect, so their own size
        // hint changes (e.g. a wrapped message) have to reach the item that
        // hosts them, otherwise the row keeps a stale, taller height.
        if (event->type() == QEvent::LayoutRequest && RefreshItemSizeHints())
            updateGeometry();

        return QListWidget::eventFilter(obj, event);
    }

    bool event(QEvent *event) override
    {
        const bool handled = QListWidget::event(event);

        switch (event->type()) {
        case QEvent::FontChange:
        case QEvent::LayoutRequest:
        case QEvent::PolishRequest:
        case QEvent::Show:
        case QEvent::StyleChange:
            if (RefreshItemSizeHints())
                updateGeometry();
            break;
        default:
            break;
        }

        return handled;
    }

private:
    bool RefreshItemSizeHints()
    {
        bool changed = false;

        for (int i = 0; i < count(); ++i) {
            auto item = this->item(i);
            auto widget = itemWidget(item);
            if (!item || !widget)
                continue;

            auto hint = widget->sizeHint();
            if (item->sizeHint() != hint) {
                item->setSizeHint(hint);
                changed = true;
            }
        }

        return changed;
    }

    int ContentHeight() const
    {
        auto *widget = const_cast<OutputsListWidget *>(this);
        widget->doItemsLayout();

        int totalHeight = frameWidth() * 2;
        const int itemCount = count();
        for (int i = 0; i < itemCount; ++i) {
            totalHeight += sizeHintForRow(i);
        }

        if (itemCount > 1) {
            totalHeight += (itemCount - 1) * spacing();
        }

        return (std::max)(totalHeight, frameWidth() * 2);
    }
};

class PushWidgetItemContainer : public QWidget
{
    PushWidget* pushWidget_ = nullptr;

public:
    explicit PushWidgetItemContainer(QWidget* parent = nullptr)
        : QWidget(parent)
    {
        auto layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
    }

    void SetPushWidget(PushWidget* pushWidget)
    {
        pushWidget_ = pushWidget;
        pushWidget_->setParent(this);
        layout()->addWidget(pushWidget_);
    }

    PushWidget* GetPushWidget() const
    {
        return pushWidget_;
    }

    QSize sizeHint() const override
    {
        return pushWidget_ ? pushWidget_->sizeHint() : QWidget::sizeHint();
    }

    QSize minimumSizeHint() const override
    {
        return pushWidget_ ? pushWidget_->minimumSizeHint() : QWidget::minimumSizeHint();
    }
};


class MultiOutputWidget : public QWidget
{
public:
    MultiOutputWidget(QWidget* parent = 0)
        : QWidget(parent)
    {
        setWindowTitle(obs_module_text("Title"));

        container_ = new QWidget(&scroll_);
        layout_ = new QVBoxLayout(container_);
        layout_->setAlignment(Qt::AlignmentFlag::AlignTop);
        layout_->setSizeConstraint(QLayout::SetMinAndMaxSize);

        // init widget
        auto editTargetsButton = new QPushButton(obs_module_text("Btn.EditTargets"), container_);
        QObject::connect(editTargetsButton, &QPushButton::clicked, this, [this] { EditTargets(); });
        layout_->addWidget(editTargetsButton);

        // start all, stop all
        auto allBtnContainer = new QWidget(this);
        auto allBtnLayout = new QHBoxLayout();
        auto startAllButton = new QPushButton(obs_module_text("Btn.StartAll"), allBtnContainer);
        allBtnLayout->addWidget(startAllButton);
        auto stopAllButton = new QPushButton(obs_module_text("Btn.StopAll"), allBtnContainer);
        allBtnLayout->addWidget(stopAllButton);
        allBtnContainer->setLayout(allBtnLayout);
        layout_->addWidget(allBtnContainer);

        QObject::connect(startAllButton, &QPushButton::clicked, [this]() {
            for (auto x : GetAllPushWidgets())
                x->StartStreaming();
        });
        QObject::connect(stopAllButton, &QPushButton::clicked, [this]() {
            for (auto x : GetAllPushWidgets())
                x->StopStreaming();
        });

        // load and show outputs
        outputsContainer_ = new OutputsListWidget(container_);
        stagingContainer_ = new QWidget(this);
        stagingContainer_->hide();
        outputsContainer_->setDragDropMode(QAbstractItemView::InternalMove);
        outputsContainer_->setSelectionMode(QAbstractItemView::SingleSelection);
        outputsContainer_->setDropIndicatorShown(true);
        outputsContainer_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Maximum);
        outputsContainer_->setSizeAdjustPolicy(QAbstractScrollArea::AdjustToContents);
        outputsContainer_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        outputsContainer_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        outputsContainer_->setStyleSheet(
            "QListWidget {"
            "   padding: 0px;"
            "   margin: 0px;"
            "   border: none;"
            "   background: transparent;"
            "}"
            "QListWidget::item:selected, QListWidget::item:active {"
            "   border: none;"
            "   background: transparent;"
            "}"
            "QListWidget::item:hover, QListWidget::item:hover:selected, QListWidget::item:hover:active {"
            "   border: none;"
            "   background: rgba(127, 127, 127, 0.1);"
            "   cursor: move;"
            "}"
        );
        LoadConfig();
        connect(
            outputsContainer_->model(),
            &QAbstractItemModel::rowsMoved,
            this,
            &MultiOutputWidget::OnOutputMoved
        );
        layout_->addWidget(outputsContainer_);

        // donate
        if (std::string("\xe5\xa4\x9a\xe8\xb7\xaf\xe6\x8e\xa8\xe6\xb5\x81") == obs_module_text("Title"))
        {
            auto cr = new QWidget(container_);
            auto innerLayout = new QGridLayout(cr);
            innerLayout->setAlignment(Qt::AlignmentFlag::AlignLeft);

            auto label = new QLabel(u8"该插件免费提供，\r\n如您是付费取得，可向商家申请退款\r\n免费领红包或投喂支持插件作者。", cr);
            innerLayout->addWidget(label, 0, 0, 1, 2);
            innerLayout->setColumnStretch(0, 4);
            auto label2 = new QLabel(u8"作者：雷鸣", cr);
            innerLayout->addWidget(label2, 1, 0, 1, 1);
            auto btnFeed = new QPushButton(u8"支持", cr);
            innerLayout->addWidget(btnFeed, 1, 1, 1, 1);
            
            QObject::connect(btnFeed, &QPushButton::clicked, [this]() {
                const char redbagpng[] = 
                    "iVBORw0KGgoAAAANSUhEUgAAAJgAAACXAQMAAADTWgC3AAAABlBMVEUAAAD///+l2Z/dAAAAAWJLR0Q"
                    "AiAUdSAAAAAlwSFlzAAAuIwAALiMBeKU/dgAAAWtJREFUSMe1lk2OgzAMhY1YZJkj5CbkYkggcTG4SY"
                    "6QZRaonmcHqs7PYtTaVVWSLxJu7JfnEP/+0H9ZIaKRA0aZz4QJJXuGQFsJO9HU104H1ihuTENl4IS12"
                    "YmVcFSa4unJuE2xZV69mOav5XrX6nRgMi6Ii+3Nr9p4k8m7w5OtmOVbzw8ZrOmbxs0Y/ktENMlfnQnx"
                    "NweG2vB1ZrZCPoyPfmbwXWSPiz1DvIrHwOHgFQsQtTkrmG6McRvqUu4aGbM28Cm1wRM62HtOP2DwkFF"
                    "ypKVoU/dEa8Y9rtaFJLg5EzscoSfBKMWgZ8aY9bj4EQ1jo9GDIR68kKukMCF/6pPWTPW0R9XulVNzpj"
                    "6Z5ZzMpOZrzvRElPC49Awx2LOi3k7aP+akhnL1AEMmPYphvtqeGD032TPt5zB2kQBq5Mgo9hrl7lceT"
                    "MQsEkD80YH1O9xRw9Vzn/cSQ6Y6EK1JH3nVxvss/GCf3L3/YF97Nxv6vuoIAwAAAABJRU5ErkJggg=="
                    ;
                const char alipaypng[] = 
                    "iVBORw0KGgoAAAANSUhEUgAAALsAAAC4AQMAAACByg+HAAAABlBMVEUAAAD///+l2Z/dAAAAAWJLR0Q"
                    "AiAUdSAAAAAlwSFlzAAAuIwAALiMBeKU/dgAAAVtJREFUWMPNmEGugzAMRM0qx+CmIbkpx8gK1zM2/U"
                    "L66w4RogqvC5dhxqbm/6/TfgEuwzr8PNwnjhP7pgYNxR1r97XPhUvxjUsPztj0hkJ7O7c4m/V3gCg36"
                    "r5Q68uA7SHtaC8BlBbP2T4awFNzEaANOtSt4+EPEciEiKJn2eCZJSIQ5XbU5yFt+HNUfIgBNqFo6Grh"
                    "BDxttIQcoL5ICrsTbdAYWgBPIltxK7uVRaeLQToTFRMbb+JoYoAHjsG63UWXtFIQm2w/mV9x9vodUnC"
                    "vCWfuiA+oqwaLH7Al8qL/aS4GA9I6zkz/bbFBSsHVKi++Dftg89YC53DDq8iLTJCSVgcq6DlMZGRkzm"
                    "pBtW2jRRH3flU3UIIacWBLduv0gxzwltGTaUtOFS4HVSJHnBp35jvAsbJnV/RbewWgtLVyAlODkjZSd"
                    "eMrkNfsIwX3awYfuLLEaGKg/OvlAz+wXVruSNSgAAAAAElFTkSuQmCC";
                const char wechatpng[] = 
                    "iVBORw0KGgoAAAANSUhEUgAAAK8AAACtAQMAAAD8lL09AAAABlBMVEUAAAD///+l2Z/dAAAAAWJLR0Q"
                    "AiAUdSAAAAAlwSFlzAAAuIwAALiMBeKU/dgAAAbpJREFUSMe9l0GugzAMRI26yDJHyE3Si1WiEhcrN8"
                    "kRWLJA8Z9xaNUv/eUfUIXgqQtn4pkY87+ubv+Cd8O1T3g2y4unzveqxXf3BniUeLKa3XcxrnZr+32zg"
                    "iXPDvy0S/C04WYo4jpsKCK97FH2K3DovfqzoJzAX9sgwtFVNS/tvH03mwYPs6zb7PjDrf22lAZT6ugq"
                    "wwtaCzLYWLwO13yUUQl3N70yDSTFWOqCJbORsdloLYguxrSNgxyWhl3Z0l2LjWaZUE541qaRFUqM342"
                    "5sDTYdY5EZE1KjHU/z25+0UV3yi/GE4LeubHe0V9QYFZjEOhN70QOmp0JocSdGT82Nh+D7nrcQoHkDO"
                    "GOcmLnhXil3vAsy5nRWhS9SjGkhmMiddHIMO6580oMu5a0xpAC0aOSOHd0mC+jodjNnhyVqDH1Tj3Ts"
                    "0hEm3CGv7dYhDkdQGr0cOJxxquMM02GI44g+tKiqwwZVd4HugjHfOKxeEYvQ9jVOKawzrRnQkQSf4Yz"
                    "EeasiWHhwfYNF8WkIscc985pKCaGSzA9S6eGAmpMvRlFzonBLZ6qFp8nyhxSM/IP+3x2arDwc/kHxnM"
                    "tm62qBBUAAAAASUVORK5CYII=";
                auto donateWnd = new QDialog();
                donateWnd->setWindowTitle(u8"赞助");
                QTabWidget* tab = new QTabWidget(donateWnd);
                auto redbagQr = new QLabel(donateWnd);
                auto redbagQrBmp = QPixmap::fromImage(QImage::fromData(QByteArray::fromBase64(QByteArray::fromRawData(redbagpng, sizeof(redbagpng) - 1)), "png"));
                redbagQr->setPixmap(redbagQrBmp);
                tab->addTab(redbagQr, u8"支付宝领红包");
                auto aliQr = new QLabel(donateWnd);
                auto aliQrBmp = QPixmap::fromImage(QImage::fromData(QByteArray::fromBase64(QByteArray::fromRawData(alipaypng, sizeof(alipaypng) - 1)), "png"));
                aliQr->setPixmap(aliQrBmp);
                tab->addTab(aliQr, u8"支付宝打赏");
                auto weQr = new QLabel(donateWnd);
                auto weQrBmp = QPixmap::fromImage(QImage::fromData(QByteArray::fromBase64(QByteArray::fromRawData(wechatpng, sizeof(wechatpng) - 1)), "png"));
                weQr->setPixmap(weQrBmp);
                tab->addTab(weQr, u8"微信打赏");

                auto layout = new QGridLayout();
                layout->setRowStretch(0, 1);
                layout->setColumnStretch(0, 1);
                layout->addWidget(new QLabel(u8"打赏并非购买，不提供退款。", donateWnd), 0, 0);
                layout->addWidget(tab, 1, 0);
                donateWnd->setLayout(layout);
                donateWnd->setMinimumWidth(360);
                donateWnd->exec();
            });

            layout_->addWidget(cr);
        }
        else
        {
            auto label = new QLabel(u8"<p>This plugin is provided for free. <br>Author: SoraYuki (<a href=\"https://paypal.me/sorayuki0\">donate</a>) </p>", container_);
            label->setTextFormat(Qt::RichText);
            label->setTextInteractionFlags(Qt::TextBrowserInteraction);
            label->setOpenExternalLinks(true);
            layout_->addWidget(label);
        }

        auto extensionCredit = new QLabel(
            u8"TikTok Extension By: Loukious (<a href=\"https://buymeacoffee.com/loukious/\">donate</a>)", container_);
        extensionCredit->setTextFormat(Qt::RichText);
        extensionCredit->setTextInteractionFlags(Qt::TextBrowserInteraction);
        extensionCredit->setOpenExternalLinks(true);
        extensionCredit->setWordWrap(true);
        layout_->addWidget(extensionCredit);

        scroll_.setWidgetResizable(true);
        scroll_.setWidget(container_);

        auto fullLayout = new QGridLayout(this);
        fullLayout->setContentsMargins(0, 0, 0, 0);
        fullLayout->setRowStretch(0, 1);
        fullLayout->setColumnStretch(0, 1);
        fullLayout->addWidget(&scroll_, 0, 0);
    }

    QSize sizeHint() const override
    {
        auto hint = QWidget::sizeHint();
        if (container_) {
            const auto width = container_->sizeHint().width() + scroll_.frameWidth() * 2 +
                scroll_.verticalScrollBar()->sizeHint().width();
            hint.setWidth((std::max)(hint.width(), width));
        }
        return hint;
    }

protected:
    void showEvent(QShowEvent* event) override
    {
        QWidget::showEvent(event);
        ScheduleDockFit();
    }

public:
    std::list<PushWidget*> GetAllPushWidgets()
    {
        std::list<PushWidget*> result;
        std::unordered_set<PushWidget*> seen;
        for (int row = 0; row < outputsContainer_->count(); ++row) {
            auto item = outputsContainer_->item(row);
            if (!item) {
                continue;
            }

            auto itemContainer = dynamic_cast<PushWidgetItemContainer*>(outputsContainer_->itemWidget(item));
            auto pushWidget = itemContainer ? itemContainer->GetPushWidget() : nullptr;
            if (pushWidget && seen.insert(pushWidget).second) {
                result.push_back(pushWidget);
            }
        }
        for (auto pushWidget : stagedWidgets_) {
            if (pushWidget && seen.insert(pushWidget).second)
                result.push_back(pushWidget);
        }
        return result;
    }

    void SaveConfig()
    {
        SaveMultiOutputConfig();
    }

    void OnOutputMoved(
        const QModelIndex &parent,
        int start,
        int end,
        const QModelIndex &destination,
        int row
    )
    {
        // QListWidget uses a single root parent for internal move operations.
        if (parent != destination) {
            return;
        }

        const int count = outputsContainer_->count();
        if (count <= 0 || start < 0 || end < start || row < 0 || row > count) {
            return;
        }

        auto &targets = GlobalMultiOutputConfig().targets;
        std::unordered_map<std::string, OutputTargetConfigPtr> targetById;
        targetById.reserve(targets.size());
        for (auto &target : targets) {
            if (target) {
                targetById.emplace(target->id, target);
            }
        }

        std::remove_reference_t<decltype(targets)> reordered;
        for (int i = 0; i < count; ++i) {
            auto item = outputsContainer_->item(i);
            if (!item) {
                continue;
            }

            auto id = item->data(Qt::UserRole).toString().toStdString();
            auto it = targetById.find(id);
            if (it == targetById.end()) {
                continue;
            }

            reordered.emplace_back(it->second);
            targetById.erase(it);
        }

        // Keep unmatched items in their previous order to avoid accidental loss.
        if (!targetById.empty()) {
            for (auto &target : targets) {
                if (!target) {
                    continue;
                }
                auto it = targetById.find(target->id);
                if (it == targetById.end()) {
                    continue;
                }
                reordered.emplace_back(it->second);
                targetById.erase(it);
            }
        }

        targets.swap(reordered);

        SaveConfig();
        outputsContainer_->clearSelection();
    }

    void LoadConfig()
    {
        for (auto pushWidget : GetAllPushWidgets()) {
            pushWidget->setParent(nullptr);
            delete pushWidget;
        }
        stagedWidgets_.clear();
        outputsContainer_->clear();

        GlobalMultiOutputConfig() = {};
        if (!LoadMultiOutputConfig()) {
            return;
        }

        for(auto x: GlobalMultiOutputConfig().targets)
        {
            AddPushWidget(x->id);
        }
        if (isVisible())
            ScheduleDockFit();
    }

    void ApplyEditedConfig(MultiOutputConfig edited)
    {
        auto& global = GlobalMultiOutputConfig();
        const MultiOutputConfig oldConfig = global;
        const auto oldWidgets = GetAllPushWidgets();
        GlobalConfigUpdateContext updateContext;

        DetachPushWidgets();
        for (auto pushWidget : oldWidgets)
            pushWidget->UpdateConfig(edited, updateContext);

        global = std::move(edited);

        std::unordered_map<std::string, PushWidget*> widgetsById;
        for (auto pushWidget : oldWidgets)
            widgetsById.emplace(pushWidget->GetTargetId(), pushWidget);

        for (const auto& target : global.targets) {
            auto existing = widgetsById.find(target->id);
            if (existing != widgetsById.end()) {
                AttachPushWidget(existing->second);
                widgetsById.erase(existing);
            } else {
                AddPushWidget(target->id);
            }
        }

        std::vector<std::string> failedDeletes;
        const auto remainingWidgets = stagedWidgets_;
        for (auto pushWidget : remainingWidgets) {
            if (!pushWidget->IsBusy()) {
                stagedWidgets_.remove(pushWidget);
                pushWidget->deleteLater();
                continue;
            }

            auto target = pushWidget->GetTargetConfig();
            if (target) {
                global.targets.push_back(target);
                if (target->videoConfig && !global.FindVideoConfig(*target->videoConfig)) {
                    auto videoConfig = oldConfig.FindVideoConfig(*target->videoConfig);
                    if (videoConfig)
                        global.videoConfig.push_back(videoConfig);
                }
                if (target->audioConfig && !global.FindAudioConfig(*target->audioConfig)) {
                    auto audioConfig = oldConfig.FindAudioConfig(*target->audioConfig);
                    if (audioConfig)
                        global.audioConfig.push_back(audioConfig);
                }
                failedDeletes.push_back(target->name);
            }
            AttachPushWidget(pushWidget);
        }

        SaveConfig();
        ScheduleDockFit();

        std::unordered_set<std::string> shownNotices;
        QStringList messages;
        for (const auto& notice : updateContext.notices) {
            if (shownNotices.insert(notice).second)
                messages.push_back(QString::fromUtf8(notice));
        }
        if (!failedDeletes.empty()) {
            messages.push_back(QString::fromUtf8(obs_module_text("Notice.DeleteFailed")));
            for (const auto& name : failedDeletes)
                messages.push_back(QString::fromUtf8(name));
        }
        if (!messages.empty()) {
            QMessageBox(
                QMessageBox::Icon::Information,
                obs_module_text("Notice.Title"),
                messages.join("\n"),
                QMessageBox::StandardButton::Ok,
                this
            ).exec();
        }
    }

private:
    // Main widget of this module's dock
    QWidget* container_ = 0;
    // The layout of the root widget
    QVBoxLayout* layout_ = 0;
    // Scrollable area in case of overflows of content
    QScrollArea scroll_;
    // Widget, that contains output source widgets
    QListWidget* outputsContainer_ = 0;
    QWidget* stagingContainer_ = nullptr;
    std::list<PushWidget*> stagedWidgets_;

    void ScheduleDockFit()
    {
        QTimer::singleShot(0, this, [this] {
            auto dock = qobject_cast<QDockWidget*>(parentWidget());
            if (!dock || !dock->isVisible())
                return;
            auto mainWindow = qobject_cast<QMainWindow*>(dock->parentWidget());
            auto screen = dock->screen();
            const int screenWidth = screen ? screen->availableGeometry().width() : sizeHint().width();
            const int maxWidth = !dock->isFloating() && mainWindow ? mainWindow->width() / 2 : screenWidth / 2;
            const int frame = (std::max)(0, dock->width() - width());
            const int preferred = (std::min)(sizeHint().width() + frame, maxWidth);
            if (preferred <= dock->width())
                return;
            if (dock->isFloating())
                dock->resize(preferred, dock->height());
            else if (mainWindow)
                mainWindow->resizeDocks({dock}, {preferred}, Qt::Horizontal);
        });
    }

    void EditTargets(const std::string& initialTargetId = {})
    {
        auto& global = GlobalMultiOutputConfig();
        GlobalEditSnapshot snapshot;
        for (auto widget : GetAllPushWidgets()) {
            if (!widget->IsBusy())
                continue;

            auto targetId = widget->GetTargetId();
            snapshot.activeTargetIds.insert(targetId);
            auto target = global.FindTarget(targetId);
            if (!target)
                continue;
            if (target->videoConfig && global.FindVideoConfig(*target->videoConfig))
                snapshot.activeVideoConfigIds.insert(*target->videoConfig);
            if (target->audioConfig && global.FindAudioConfig(*target->audioConfig))
                snapshot.activeAudioConfigIds.insert(*target->audioConfig);
        }

        auto result = showEditTargetsDialog(SerializeMultiOutputConfig(global), snapshot, this, initialTargetId);
        if (!result)
            return;
        if (auto edited = DeserializeMultiOutputConfig(*result))
            ApplyEditedConfig(std::move(*edited));
    }

    // Targets are added/removed through the "Edit Targets" dialog, which
    // rebuilds the whole list via LoadConfig().
    PushWidget* AddPushWidget(const std::string& targetId)
    {
        auto pushWidget = createPushWidget(targetId, stagingContainer_, [this, targetId] { EditTargets(targetId); });
        AttachPushWidget(pushWidget);
        return pushWidget;
    }

    void DetachPushWidgets()
    {
        for (auto pushWidget : GetAllPushWidgets()) {
            if (pushWidget->parentWidget() == stagingContainer_)
                continue;
            pushWidget->setParent(stagingContainer_);
            stagedWidgets_.push_back(pushWidget);
        }
        outputsContainer_->clear();
    }

    void AttachPushWidget(PushWidget* pushWidget)
    {
        if (!pushWidget)
            return;

        stagedWidgets_.remove(pushWidget);
        auto shell = new PushWidgetItemContainer(outputsContainer_->viewport());
        shell->SetPushWidget(pushWidget);

        QListWidgetItem* listItem = new QListWidgetItem();
        listItem->setData(Qt::UserRole, QString::fromStdString(pushWidget->GetTargetId()));
        listItem->setSizeHint(shell->sizeHint());
        outputsContainer_->addItem(listItem);
        outputsContainer_->setItemWidget(listItem, shell);
        shell->installEventFilter(outputsContainer_);
        pushWidget->installEventFilter(outputsContainer_);
    }
};

class MultiBandwidthStatus : public QObject {
    QPointer<QMainWindow> mainwin_;
    QPointer<QLabel> obsKbpsLabel_;
    QPointer<QToolButton> button_;
    QPointer<QWidget> popup_;
    QPointer<QTableWidget> table_;
    QTimer timer_;
    std::function<std::list<PushWidget*>()> getWidgets_;
    uint64_t lastMainBytes_ = 0;
    std::chrono::steady_clock::time_point lastMainTime_{};
    double lastMainKbps_ = 0.0;
    bool mainWasActive_ = false;
    bool obsKbpsHidden_ = false;

    static QString FormatKbps(double kbps)
    {
        return QStringLiteral("%1 kbps").arg(QLocale().toString(static_cast<qint64>(std::llround(std::max(0.0, kbps)))));
    }

    static QString FormatDropped(int dropped, int total)
    {
        if (dropped <= 0) return QStringLiteral("0");
        const double pct = total > 0 ? (100.0 * dropped / total) : 0.0;
        return QStringLiteral("%1 (%2%)").arg(dropped).arg(pct, 0, 'f', 1);
    }

    void SetObsKbpsCollapsed(bool collapsed)
    {
        if (!obsKbpsLabel_ || obsKbpsHidden_ == collapsed) return;
        obsKbpsHidden_ = collapsed;
        if (collapsed) {
            obsKbpsLabel_->setMaximumWidth(0);
        } else {
            obsKbpsLabel_->setMaximumWidth(QWIDGETSIZE_MAX);
            obsKbpsLabel_->setMinimumWidth(0);
        }
    }

    void EnsurePopup()
    {
        if (popup_) return;
        popup_ = new QWidget(mainwin_, Qt::Popup | Qt::FramelessWindowHint);
        popup_->setObjectName("multiBandwidthPopup");
        popup_->setStyleSheet(QStringLiteral(
            "QWidget#multiBandwidthPopup { background: #1e2028; border: 1px solid #3c404d; border-radius: 6px; }"
            "QTableWidget { background: transparent; color: #eceff4; border: none; gridline-color: #2e323d; }"
            "QHeaderView::section { background: #262933; color: #aeb4c2; border: none; padding: 4px 8px; font-weight: 600; }"));
        auto* layout = new QVBoxLayout(popup_);
        layout->setContentsMargins(8, 8, 8, 8);
        layout->setSpacing(4);
        auto* title = new QLabel(obs_module_text("Bandwidth.Title"), popup_);
        title->setStyleSheet(QStringLiteral("color: #ffffff; font-weight: 700; padding: 2px 4px;"));
        layout->addWidget(title);
        table_ = new QTableWidget(0, 3, popup_);
        table_->setHorizontalHeaderLabels({
            obs_module_text("Bandwidth.Stream"),
            obs_module_text("Bandwidth.Bitrate"),
            obs_module_text("Bandwidth.Dropped"),
        });
        table_->verticalHeader()->hide();
        table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
        table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
        table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table_->setSelectionMode(QAbstractItemView::NoSelection);
        table_->setFocusPolicy(Qt::NoFocus);
        table_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        table_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        layout->addWidget(table_);
    }

    void PopulatePopup(const std::vector<StreamBandwidthEntry>& entries, double totalKbps, int totalDropped, int totalFrames)
    {
        if (!popup_ || !table_) return;
        const int rows = static_cast<int>(entries.size()) + 1;
        table_->setRowCount(rows);
        auto setCell = [&](int r, int c, const QString& text, Qt::Alignment align, bool bold, const QColor& color = {}) {
            auto* item = table_->item(r, c);
            if (!item) {
                item = new QTableWidgetItem;
                table_->setItem(r, c, item);
            }
            item->setText(text);
            item->setTextAlignment(align);
            auto f = table_->font();
            f.setBold(bold);
            item->setFont(f);
            if (color.isValid()) item->setForeground(color);
        };
        for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
            const auto& e = entries[i];
            setCell(i, 0, e.name, Qt::AlignLeft | Qt::AlignVCenter, false);
            setCell(i, 1, FormatKbps(e.kbps), Qt::AlignRight | Qt::AlignVCenter, false);
            setCell(i, 2, FormatDropped(e.droppedFrames, e.totalFrames), Qt::AlignRight | Qt::AlignVCenter,
                false, e.droppedFrames > 0 ? QColor(QStringLiteral("#f39c12")) : QColor(QStringLiteral("#9aa0a6")));
        }
        const int totalRow = static_cast<int>(entries.size());
        setCell(totalRow, 0, obs_module_text("Bandwidth.Total"), Qt::AlignLeft | Qt::AlignVCenter, true, QColor(QStringLiteral("#ffffff")));
        setCell(totalRow, 1, FormatKbps(totalKbps), Qt::AlignRight | Qt::AlignVCenter, true, QColor(QStringLiteral("#2ecc71")));
        setCell(totalRow, 2, FormatDropped(totalDropped, totalFrames), Qt::AlignRight | Qt::AlignVCenter,
            true, totalDropped > 0 ? QColor(QStringLiteral("#f39c12")) : QColor(QStringLiteral("#9aa0a6")));

        table_->resizeRowsToContents();
        int tableHeight = table_->horizontalHeader()->height() + 4;
        for (int r = 0; r < rows; ++r) tableHeight += table_->rowHeight(r);
        table_->setFixedHeight(tableHeight);
        popup_->setFixedWidth(360);
        popup_->adjustSize();
    }

    void TogglePopup()
    {
        if (!button_) return;
        EnsurePopup();
        if (popup_->isVisible()) {
            popup_->hide();
            return;
        }
        Refresh();
        if (!button_->isVisible()) return;
        const QPoint topLeft = button_->mapToGlobal(QPoint(0, 0));
        int x = topLeft.x() + button_->width() - popup_->width();
        int y = topLeft.y() - popup_->height() - 4;
        if (auto* screen = button_->screen()) {
            const QRect avail = screen->availableGeometry();
            x = std::clamp(x, avail.left() + 4, avail.right() - popup_->width() - 4);
            if (y < avail.top() + 4) y = topLeft.y() + button_->height() + 4;
        }
        popup_->move(x, y);
        popup_->show();
    }

    void Refresh()
    {
        std::vector<StreamBandwidthEntry> entries;
        const auto now = std::chrono::steady_clock::now();

        OBSOutputAutoRelease mainOut(obs_frontend_get_streaming_output());
        if (mainOut && obs_output_active(mainOut)) {
            const uint64_t bytes = obs_output_get_total_bytes(mainOut);
            if (!mainWasActive_ || bytes < lastMainBytes_) {
                lastMainBytes_ = bytes;
                lastMainTime_ = now;
                lastMainKbps_ = 0.0;
            } else {
                const double sec = std::chrono::duration<double>(now - lastMainTime_).count();
                if (sec >= 0.5) {
                    lastMainKbps_ = static_cast<double>(bytes - lastMainBytes_) * 8.0 / sec / 1000.0;
                    lastMainBytes_ = bytes;
                    lastMainTime_ = now;
                }
            }
            mainWasActive_ = true;
            entries.push_back({
                QString::fromUtf8(obs_module_text("Bandwidth.MainStream")),
                lastMainKbps_,
                obs_output_get_frames_dropped(mainOut),
                obs_output_get_total_frames(mainOut),
            });
        } else {
            mainWasActive_ = false;
            lastMainBytes_ = 0;
            lastMainKbps_ = 0.0;
        }

        if (getWidgets_) {
            for (auto* w : getWidgets_()) {
                if (!w) continue;
                auto sub = w->GetLiveBandwidth();
                entries.insert(entries.end(), sub.begin(), sub.end());
            }
        }

        if (!button_) return;
        if (entries.empty()) {
            button_->hide();
            if (popup_ && popup_->isVisible()) popup_->hide();
            SetObsKbpsCollapsed(false);
            return;
        }

        double totalKbps = 0.0;
        int totalDropped = 0;
        int totalFrames = 0;
        QStringList tipLines;
        for (const auto& e : entries) {
            totalKbps += e.kbps;
            totalDropped += e.droppedFrames;
            totalFrames += e.totalFrames;
            tipLines << QStringLiteral("%1: %2").arg(e.name, FormatKbps(e.kbps));
        }
        tipLines << QStringLiteral("─────────────");
        tipLines << QStringLiteral("%1: %2").arg(QString::fromUtf8(obs_module_text("Bandwidth.Total")), FormatKbps(totalKbps));
        tipLines << QString::fromUtf8(obs_module_text("Bandwidth.ClickHint"));

        SetObsKbpsCollapsed(true);
        const QString label = entries.size() > 1
            ? QStringLiteral("%1 (%2) \u25BE").arg(FormatKbps(totalKbps)).arg(entries.size())
            : QStringLiteral("%1 \u25BE").arg(FormatKbps(totalKbps));
        button_->setText(label);
        button_->setToolTip(tipLines.join('\n'));
        if (!button_->isVisible()) button_->show();
        if (popup_ && popup_->isVisible())
            PopulatePopup(entries, totalKbps, totalDropped, totalFrames);
    }

public:
    MultiBandwidthStatus(QMainWindow* mainwin, std::function<std::list<PushWidget*>()> getWidgets, QObject* parent = nullptr)
        : QObject(parent), mainwin_(mainwin), getWidgets_(std::move(getWidgets))
    {
        if (!mainwin_ || !mainwin_->statusBar()) return;
        auto* statusBar = mainwin_->statusBar();
        obsKbpsLabel_ = statusBar->findChild<QLabel*>(QStringLiteral("kbps"));

        button_ = new QToolButton(statusBar);
        button_->setObjectName("multiBandwidthStatus");
        button_->setAutoRaise(true);
        button_->setCursor(Qt::PointingHandCursor);
        button_->setStyleSheet(QStringLiteral(
            "QToolButton#multiBandwidthStatus { border: none; padding: 1px 6px; background: transparent; }"
            "QToolButton#multiBandwidthStatus:hover { background: rgba(255,255,255,0.10); border-radius: 3px; }"));
        button_->hide();

        bool inserted = false;
        if (obsKbpsLabel_ && obsKbpsLabel_->parentWidget()) {
            if (auto* box = qobject_cast<QHBoxLayout*>(obsKbpsLabel_->parentWidget()->layout())) {
                const int idx = box->indexOf(obsKbpsLabel_);
                if (idx >= 0) {
                    box->insertWidget(idx + 1, button_);
                    inserted = true;
                }
            }
        }
        if (!inserted) statusBar->addPermanentWidget(button_);

        connect(button_, &QToolButton::clicked, this, [this] { TogglePopup(); });
        connect(&timer_, &QTimer::timeout, this, [this] { Refresh(); });
        timer_.start(1000);
    }

    ~MultiBandwidthStatus() override
    {
        timer_.stop();
        SetObsKbpsCollapsed(false);
        if (popup_) popup_->deleteLater();
        if (button_) button_->deleteLater();
    }
};

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-multi-rtmp", "en-US")
OBS_MODULE_AUTHOR("雷鳴 (@sorayukinoyume)")

bool obs_module_load()
{
    auto mainwin = (QMainWindow*)obs_frontend_get_main_window();
    if (mainwin == nullptr)
        return false;
    char* configDirectory = obs_module_config_path("");
    if (configDirectory) {
        tiktok_set_client_versions_directory(QString::fromUtf8(configDirectory));
        tiktok_set_sdk_session_directory(QString::fromUtf8(configDirectory));
        bfree(configDirectory);
    }
    char* quotaDirectory = obs_module_config_path("rapidapi-quota");
    if (quotaDirectory) {
        SetRapidApiQuotaDirectory(QString::fromUtf8(quotaDirectory));
        bfree(quotaDirectory);
    }
    RegisterTikTokRtmpOutputs();
    RegisterPrimaryTikTokOutput();
    InstallPrimaryTikTokFrontend();
    QMetaObject::invokeMethod(mainwin, []() {
        s_service.uiThread_ = QThread::currentThread();
    });

    auto dock = new MultiOutputWidget();
    dock->setObjectName("obs-multi-rtmp-dock");
    if (!obs_frontend_add_dock_by_id("obs-multi-rtmp-dock", obs_module_text("Title"), dock))
    {
        delete dock;
        return false;
    }
    new MultiBandwidthStatus(mainwin, [dock]() { return dock->GetAllPushWidgets(); }, dock);
    RegisterTikTokChatDock();
    RegisterTikTokStatsDock();
    obs_frontend_add_tools_menu_item(obs_module_text("Safety.Check"), [](void*) {
        auto* mainWindow = static_cast<QWidget*>(obs_frontend_get_main_window());
        if (OpenLiveTikTokSafety({}, mainWindow)) return;
        for (const auto& target : GlobalMultiOutputConfig().targets) {
            if (target && target->connectionMethod == ConnectionMethod::TikTokLiveStudio) {
                OpenTikTokSafety(*target, mainWindow);
                return;
            }
        }
        QMessageBox::information(mainWindow, obs_module_text("Safety.Title"), obs_module_text("Safety.NoLiveTarget"));
    }, nullptr);
    obs_frontend_add_tools_menu_item(obs_module_text("Chat.ToolsAddChatOverlay"), [](void*) {
        AddChatOverlayToCurrentScene(false);
    }, nullptr);
    obs_frontend_add_tools_menu_item(obs_module_text("Chat.ToolsAddAlertsOverlay"), [](void*) {
        AddChatOverlayToCurrentScene(true);
    }, nullptr);

    obs_hotkey_register_frontend(
        "obs-multi-rtmp.start_all",
        obs_module_text("Hotkey.StartAllTargets"),
        [](void* private_data, obs_hotkey_id, obs_hotkey_t*, bool pressed) {
            auto dock = static_cast<MultiOutputWidget*>(private_data);
            if (!pressed || !dock)
                return;
            for (auto x : dock->GetAllPushWidgets())
                x->StartStreaming();
        },
        dock
    );
    obs_hotkey_register_frontend(
        "obs-multi-rtmp.stop_all",
        obs_module_text("Hotkey.StopAllTargets"),
        [](void* private_data, obs_hotkey_id, obs_hotkey_t*, bool pressed) {
            auto dock = static_cast<MultiOutputWidget*>(private_data);
            if (!pressed || !dock)
                return;
            for (auto x : dock->GetAllPushWidgets())
                x->StopStreaming();
        },
        dock
    );

    blog(LOG_INFO, TAG "version: %s by SoraYuki https://github.com/sorayuki/obs-multi-rtmp/", PLUGIN_VERSION);

    obs_frontend_add_event_callback(
        [](enum obs_frontend_event event, void *private_data) {
            auto dock = static_cast<MultiOutputWidget*>(private_data);

            if (event == OBS_FRONTEND_EVENT_STREAMING_STARTING) {
                OBSOutputAutoRelease output = obs_frontend_get_streaming_output();
                CaptureStreamingVideoEncoderCanvases(output);
            } else if (event == OBS_FRONTEND_EVENT_STREAMING_STOPPED || event == OBS_FRONTEND_EVENT_PROFILE_CHANGED ||
                       event == OBS_FRONTEND_EVENT_EXIT) {
                CaptureStreamingVideoEncoderCanvases(nullptr);
            }

            for(auto x: dock->GetAllPushWidgets())
                x->OnOBSEvent(event);

            if (event == obs_frontend_event::OBS_FRONTEND_EVENT_EXIT)
            {   
                StopTikTokChatDock();
                StopTikTokStatsDock();
                dock->SaveConfig();
            }
            else if (event == obs_frontend_event::OBS_FRONTEND_EVENT_PROFILE_CHANGED)
            {
                dock->LoadConfig();
            }
        }, dock
    );

    return true;
}

const char *obs_module_description(void)
{
    return "Multiple RTMP Output Plugin";
}

void obs_module_unload()
{
    ShutdownTikTokSafety();
    ReleasePrimaryTikTokObjects();
}
