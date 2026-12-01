/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Other peripherals configuration UI module.
 *
 * Authors: Joakim L. Gilje <jgilje@jgilje.net>
 *          Jasmine Iwanek <jriwanek@gmail.com>
 *          Marcos Alves
 *
 *          Copyright 2021 Joakim L. Gilje
 *          Copyright 2025 Jasmine Iwanek
 *          Copyright 2026 Marcos Alves
 */
#include <cstdint>
#include <cstdio>
#include <vector>

#include <QSignalBlocker>
#include <QListWidgetItem>
#include <QTimer>
#include <QStringBuilder>
#ifdef USE_VFIO
#    include <algorithm>
#    include <cstring>

#    include <QDir>
#    include <QFile>
#    include <QHash>
#    include <QProcess>
#    include <QStandardItemModel>
#endif

extern "C" {
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/machine.h>
#include <86box/mcamem.h>
#include <86box/isamem.h>
#include <86box/isarom.h>
#include <86box/isartc.h>
#include <86box/unittester.h>
#include <86box/softpower.h>
#include <86box/novell_cardkey.h>
#include <86box/ini.h>
#include <86box/config.h>
#include <86box/isa_bridge.h>
#include <86box/pci_xbridge.h>
#ifdef USE_VFIO
#    include <86box/ini.h>
#    include <86box/config.h>
#    include <86box/vfio.h>
#endif
}

#include "qt_settings_completer.hpp"

#include "qt_settingsotherperipherals.hpp"
#include "qt_settingspcmcia.hpp"
#include "ui_qt_settingsotherperipherals.h"

#include "qt_deviceconfig.hpp"
#include "qt_models_common.hpp"

#include "qt_defs.hpp"
#include "qt_util.hpp"

static bool
hasIsaOrSidecarBus(int machineId)
{
    return machine_has_bus(machineId, MACHINE_BUS_ISA | MACHINE_BUS_SIDECAR) > 0;
}

#ifdef USE_VFIO
enum {
    ColumnCheck = 0,
    ColumnGroup,
    ColumnLocation,
    ColumnName
};

/* Kept on the checkbox column item. */
enum {
    GroupRole = Qt::UserRole, /* IOMMU group, -1 for a device that was not found */
    ROMEnabledRole,
    ROMFileRole,
    IDRole /* vendor:device from sysfs, shown after the name */
};

/* The IOMMU group decides what can be passed through: the host has to give
   up every device in a group to pass any of them through. Once a device in a
   group is checked, the others in it show partially checked (claimed, but
   not passed through), and cycle between that and checked until no device
   in the group is checked any more. */
class VFIODeviceModel : public QStandardItemModel {
public:
    using QStandardItemModel::QStandardItemModel;

    bool setData(const QModelIndex &index, const QVariant &value, int role = Qt::EditRole) override;
};

bool
VFIODeviceModel::setData(const QModelIndex &index, const QVariant &value, int role)
{
    if ((role != Qt::CheckStateRole) || (index.column() != ColumnCheck))
        return QStandardItemModel::setData(index, value, role);

    /* A view asks for checked from partially checked, and unchecked from checked. */
    auto      state = static_cast<Qt::CheckState>(value.toInt());
    const int group = index.data(GroupRole).toInt();

    /* A device that was not found is in no group. */
    if (group < 0)
        return QStandardItemModel::setData(index, static_cast<int>((state == Qt::Unchecked) ? Qt::Unchecked : Qt::Checked), role);

    QList<QModelIndex> siblings;
    bool               otherChecked = false;
    for (int row = 0; row < rowCount(); row++) {
        const QModelIndex sibling = this->index(row, ColumnCheck);
        if ((row == index.row()) || (sibling.data(GroupRole).toInt() != group))
            continue;
        siblings.append(sibling);
        if (sibling.data(Qt::CheckStateRole).toInt() == Qt::Checked)
            otherChecked = true;
    }

    if (otherChecked) {
        if (state == Qt::Unchecked)
            state = Qt::PartiallyChecked;
    } else if (state == Qt::PartiallyChecked) {
        state = Qt::Unchecked;
    }

    if (!QStandardItemModel::setData(index, static_cast<int>(state), role))
        return false;

    /* Claim the group on the first device checked, release it on the last unchecked. */
    for (const auto &sibling : siblings) {
        const int siblingState = sibling.data(Qt::CheckStateRole).toInt();
        if ((state == Qt::Checked) && (siblingState == Qt::Unchecked))
            QStandardItemModel::setData(sibling, static_cast<int>(Qt::PartiallyChecked), role);
        else if ((state == Qt::Unchecked) && (siblingState == Qt::PartiallyChecked))
            QStandardItemModel::setData(sibling, static_cast<int>(Qt::Unchecked), role);
    }

    return true;
}

static const QString iommuGroupsPath = QStringLiteral("/sys/kernel/iommu_groups");

/* A configured location as dddd:bb:dd.f, or as written if it does not parse. */
static QString
normalizedLocation(const char *location)
{
    char buf[16];
    if (vfio_parse_location(location, buf, sizeof(buf)))
        return QString(buf);
    return QString(location);
}

/* A vendor or device ID from sysfs ("0x8086") as 4 hex digits. */
static QString
readSysfsId(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return QStringLiteral("????");

    QString id = QString::fromLatin1(file.readAll()).trimmed();
    if (id.startsWith(QStringLiteral("0x")))
        id = id.mid(2);
    return id.isEmpty() ? QStringLiteral("????") : id.rightJustified(4, '0');
}

/* A device that was found is named later, from lspci. */
static QModelIndex
appendDevice(QStandardItemModel *model, int group, const QString &location, const QString &id, const QString &name = QString())
{
    auto *check = new QStandardItem;
    check->setCheckable(true);
    check->setEditable(false);
    check->setData(group, GroupRole);
    check->setData(false, ROMEnabledRole);
    check->setData(QString(), ROMFileRole);
    check->setData(id, IDRole);

    QList<QStandardItem *> row = { check,
                                   new QStandardItem((group >= 0) ? QString::number(group) : QStringLiteral("??")),
                                   new QStandardItem(location),
                                   new QStandardItem(name) };
    for (auto *item : row)
        item->setEditable(false);
    model->appendRow(row);

    return check->index();
}
#endif

/* Slots 0..4 are ISA bridges 1..5, slots 5..6 are PCI bridges 1..2. */
static constexpr int BRIDGE_SLOTS = ISA_BRIDGE_MAX + PCI_XBRIDGE_MAX;

static inline bool
bridgeIsPci(int slot)
{
    return slot >= ISA_BRIDGE_MAX;
}

static inline int
bridgeInst(int slot)
{
    return bridgeIsPci(slot) ? slot - ISA_BRIDGE_MAX + 1 : slot + 1;
}

static void
bridgeSection(int slot, char *buf, int len)
{
    if (bridgeIsPci(slot))
        pci_xbridge_section(bridgeInst(slot), buf, len);
    else
        isa_bridge_section(bridgeInst(slot), buf, len);
}

static int *
bridgeEnabledFlag(int slot)
{
    return bridgeIsPci(slot) ? &pci_xbridge_enabled[bridgeInst(slot) - 1] : &isa_bridge_enabled[slot];
}

SettingsOtherPeripherals::SettingsOtherPeripherals(QWidget *parent)
    : QWidget(parent)
    , ui(new Ui::SettingsOtherPeripherals)
{
    ui->setupUi(this);

    /* The PC Card controller and its sockets, a tab of its own. */
    pcmcia = new SettingsPcmcia(this);
    ui->tabWidgetSound->addTab(pcmcia, QIcon(":/settings/qt/icons/pcmcia.ico"), tr("PCMCIA"));

    /* Memory expansion cards: one shared set of four slots, fed from the
       ISA board list (isamem) on ISA machines and from the MCA board list
       (mcamem) on MCA machines. */
    for (uint8_t i = 0; i < ISAMEM_MAX; ++i) {
        scMemExpCard[i] = new SettingsCompleter(findChild<QComboBox *>(QString("comboBoxMemExpCard%1").arg(i + 1)), nullptr);
        memexp_cfg_changed[i] = 0;
        isaMemoryCards[i] = isamem_type[i];
        mcaMemoryCards[i] = mcamem_type[i];
    }

    for (uint8_t i = 0; i < ISAROM_MAX; ++i) {
        scIsaRomCard[i] = new SettingsCompleter(findChild<QComboBox *>(QString("comboBoxIsaRomCard%1").arg(i + 1)), nullptr);
        isarom_cfg_changed[i] = 0;
    }

    scRTC           = new SettingsCompleter(ui->comboBoxRTC, nullptr);
    isartc_cfg_changed         = 0;

    ui->checkBoxISABugger->setChecked(bugger_enabled > 0);
    ui->checkBoxPOSTCard->setChecked(postcard_enabled > 0);
    ui->checkBoxUnitTester->setChecked(unittester_enabled > 0);
    ui->pushButtonConfigureUT->setEnabled(ui->checkBoxUnitTester->isChecked());
    ui->checkBoxKeyCard->setChecked(novell_keycard_enabled > 0);

    unittester_cfg_changed     = 0;
    softpower_cfg_changed      = 0;
    softpower_card_enabled     = softpower_enabled > 0;
    novell_keycard_cfg_changed = 0;

    /* External ISA bridges: a short list plus the controls for the
       selected entry. */
    ui->fileFieldIsaBridgeRom->setMinimumWidth(0);
    ui->fileFieldIsaBridgeRom->setMaximumWidth(QWIDGETSIZE_MAX);
    ui->fileFieldIsaBridgeRom->setFilter(tr("ROM images") % util::DlgFilter({ "bin", "rom", "vbi" }) % tr("All files") % util::DlgFilter({ "*" }, true));
    connect(ui->fileFieldIsaBridgeRom, &FileField::fileSelected, this,
            [this](const QString &fn, bool) {
                const int s = isaBridgeCurrentSlot();
                if (!isaBridgeUpdating && s >= 0)
                    isaBridge[s].romFile = fn;
            });
    connect(ui->fileFieldIsaBridgeRom, &FileField::fileTextEntered, this,
            [this](const QString &fn, bool) {
                const int s = isaBridgeCurrentSlot();
                if (!isaBridgeUpdating && s >= 0)
                    isaBridge[s].romFile = fn;
            });
    connect(ui->lineEditIsaBridgeServer, &QLineEdit::textChanged, this,
            [this](const QString &text) {
                const int s = isaBridgeCurrentSlot();
                if (!isaBridgeUpdating && s >= 0)
                    isaBridge[s].serverCmd = text;
            });
    connect(ui->checkBoxIsaBridgeServerAuto, &QCheckBox::toggled, this,
            [this](bool on) {
                const int s = isaBridgeCurrentSlot();
                if (!isaBridgeUpdating && s >= 0)
                    isaBridge[s].serverAuto = on;
            });
    connect(ui->lineEditIsaBridgeMonitor, &QLineEdit::textChanged, this,
            [this](const QString &text) {
                const int s = isaBridgeCurrentSlot();
                if (!isaBridgeUpdating && s >= 0)
                    isaBridge[s].monitorCmd = text;
            });
    connect(ui->checkBoxIsaBridgeMonitorAuto, &QCheckBox::toggled, this,
            [this](bool on) {
                const int s = isaBridgeCurrentSlot();
                if (!isaBridgeUpdating && s >= 0)
                    isaBridge[s].monitorAuto = on;
            });
    isaBridgeLoad();
    isaBridgeStatusTimer = new QTimer(this);
    connect(isaBridgeStatusTimer, &QTimer::timeout, this, [this] { isaBridgeUpdateStatus(); });
    isaBridgeStatusTimer->start(1000);
    isaBridgeUpdateStatus();
    isaBridgeRefreshList(-1);

#ifdef USE_VFIO
    vfioModel = new VFIODeviceModel(this);
    vfioModel->setHorizontalHeaderLabels({ QString(), tr("Group"), tr("Location"), tr("Name") });
    ui->treeViewVFIO->setModel(vfioModel);

    /* FileField fixes its own width; let this one stretch across the panel. */
    ui->fileFieldVFIOROM->setMinimumWidth(0);
    ui->fileFieldVFIOROM->setMaximumWidth(QWIDGETSIZE_MAX);
    ui->fileFieldVFIOROM->setFilter(tr("ROM images") % util::DlgFilter({ "bin", "rom", "vbi" }) % tr("All files") % util::DlgFilter({ "*" }, true));

    vfioEnumerate();
    vfioRestore();

    for (int i = 0; i < vfioModel->columnCount(); i++)
        ui->treeViewVFIO->resizeColumnToContents(i);

    connect(ui->treeViewVFIO->selectionModel(), &QItemSelectionModel::currentRowChanged, this,
            [this](const QModelIndex &, const QModelIndex &) { vfioUpdateControls(); });
    /* Keep the current index on the checkbox, which is the only cell the
       space key toggles; clicking a row makes the clicked cell current. */
    connect(ui->treeViewVFIO->selectionModel(), &QItemSelectionModel::currentChanged, this,
            [this](const QModelIndex &current, const QModelIndex &) {
                if (current.isValid() && (current.column() != ColumnCheck))
                    ui->treeViewVFIO->selectionModel()->setCurrentIndex(current.siblingAtColumn(ColumnCheck), QItemSelectionModel::NoUpdate);
            });
    connect(vfioModel, &QAbstractItemModel::dataChanged, this,
            [this](const QModelIndex &, const QModelIndex &, const QVector<int> &roles) {
                if (roles.isEmpty() || roles.contains(Qt::CheckStateRole))
                    vfioUpdateControls();
            });

    /* The custom ROM applies to the selected device. */
    connect(ui->checkBoxVFIOCustomROM, &QCheckBox::toggled, this, [this](bool checked) {
        if (vfioUpdating)
            return;
        const QModelIndex index = ui->treeViewVFIO->currentIndex().siblingAtColumn(ColumnCheck);
        if (index.isValid())
            vfioModel->setData(index, checked, ROMEnabledRole);
        ui->fileFieldVFIOROM->setEnabled(checked && ui->checkBoxVFIOCustomROM->isEnabled());
    });
    auto romFileChanged = [this](const QString &fileName) {
        if (vfioUpdating)
            return;
        const QModelIndex index = ui->treeViewVFIO->currentIndex().siblingAtColumn(ColumnCheck);
        if (index.isValid())
            vfioModel->setData(index, fileName, ROMFileRole);
    };
    connect(ui->fileFieldVFIOROM, &FileField::fileSelected, this, romFileChanged);
    connect(ui->fileFieldVFIOROM, &FileField::fileTextEntered, this, romFileChanged);

    if (vfioModel->rowCount() > 0)
        ui->treeViewVFIO->setCurrentIndex(vfioModel->index(0, 0));
    vfioUpdateControls();

    /* Only run lspci if the tab is ever shown. */
    connect(ui->tabWidgetSound, &QTabWidget::currentChanged, this, [this](int index) {
        if (ui->tabWidgetSound->widget(index) == ui->tabVFIO)
            vfioRequestNames();
    });
    if (ui->tabWidgetSound->currentWidget() == ui->tabVFIO)
        vfioRequestNames();
#else
    /* VFIO is only available on Linux, with the development branch. */
    ui->tabWidgetSound->removeTab(ui->tabWidgetSound->indexOf(ui->tabVFIO));
    delete ui->tabVFIO;
#endif

    onCurrentMachineChanged(machine);
}

SettingsOtherPeripherals::~SettingsOtherPeripherals()
{
    for (uint8_t i = 0; i < ISAMEM_MAX; ++i)
        delete scMemExpCard[i];

    for (uint8_t i = 0; i < ISAROM_MAX; ++i)
        delete scIsaRomCard[i];

    delete scRTC;

#ifdef USE_VFIO
    /* Killing lspci finishes it, which would name devices in a page being torn down. */
    if (vfioLspci) {
        vfioLspci->disconnect(this);
        delete vfioLspci;
    }
#endif

    delete ui;
}

void
SettingsOtherPeripherals::onCurrentMachineChanged(int machineId)
{
    if (this->machineId >= 0) {
        const bool hadMca = machine_has_bus(this->machineId, MACHINE_BUS_MCA) > 0;
        if (hadMca || hasIsaOrSidecarBus(this->machineId)) {
            int *pending = hadMca ? mcaMemoryCards : isaMemoryCards;
            for (uint8_t i = 0; i < ISAMEM_MAX; ++i) {
                auto *combo = findChild<QComboBox *>(QString("comboBoxMemExpCard%1").arg(i + 1));
                pending[i] = combo->currentData().toInt();
            }
        }
    }

    this->machineId = machineId;
    pcmcia->onCurrentMachineChanged(machineId);

    bool machineHasIsa          = (machine_has_bus(machineId, MACHINE_BUS_ISA) > 0);
    bool machineHasIsaOrSidecar = hasIsaOrSidecarBus(machineId);
    const bool nativeSoftPower = machines[machineId].init == machine_ibm5140_init;

    ui->comboBoxRTC->setEnabled(machineHasIsaOrSidecar);
    ui->checkBoxISABugger->setEnabled(machineHasIsa);
    ui->tabIsaBridge->setEnabled(machineHasIsa || (machine_has_bus(machineId, MACHINE_BUS_PCI) > 0));
    isaBridgeRefreshList(-1);
    ui->checkBoxKeyCard->setEnabled(machineHasIsa);
    ui->pushButtonConfigureKeyCard->setEnabled(machineHasIsa && ui->checkBoxKeyCard->isChecked());
    ui->checkBoxSoftPower->setEnabled(machineHasIsa && !nativeSoftPower);
    ui->pushButtonConfigureSoftPower->setEnabled(machineHasIsa && !nativeSoftPower && softpower_card_enabled);

    if (!machineHasIsa) {
        ui->checkBoxISABugger->setChecked(false);
        ui->checkBoxKeyCard->setChecked(false);
    }
    /* Native power hardware must not overwrite the optional card preference. */
    ui->checkBoxSoftPower->setChecked(nativeSoftPower || (machineHasIsa && softpower_card_enabled));

    const QVariant currentRtc = ui->comboBoxRTC->currentData();
    const int preferredRtc = currentRtc.isValid() ? currentRtc.toInt() : isartc_type;
    scRTC->removeRows();
    ui->comboBoxRTC->clear();

    int selectedRow = 0;

    // ISA RTC Cards
    auto *model = ui->comboBoxRTC->model();
    Models::Batch rtcRows(model);
    for (const auto &rtc : Models::Devices(isartc_get_device, isartc_get_internal_name, nullptr, 0)) {
        if (!device_is_valid(rtc.dev, machineId))
            continue;

        int row = rtcRows.add(rtc.name, rtc.id);
        scRTC->addDevice(rtc.dev, rtc.name);
        if (rtc.id == preferredRtc)
            selectedRow = row;
    }
    rtcRows.commit();
    ui->comboBoxRTC->setCurrentIndex(selectedRow);
    const int rtc = ui->comboBoxRTC->currentData().toInt();
    ui->pushButtonConfigureRTC->setEnabled(rtc != 0 && isartc_has_config(rtc) && machineHasIsaOrSidecar);

    // Memory Expansion Cards (shared UI: ISA or MCA boards depending on
    // the machine bus).  The isamem/mcamem databases and their config
    // globals remain separate; only the four dropdown slots are shared.
    const bool mca_bus = (machine_has_bus(machineId, MACHINE_BUS_MCA) > 0);
    const bool isa_bus = !mca_bus && hasIsaOrSidecarBus(machineId);
    const int *preferredMemoryCards = mca_bus ? mcaMemoryCards : isaMemoryCards;

    QComboBox          *mem_cbox[ISAMEM_MAX]         = { 0 };
    QAbstractItemModel *mem_models[ISAMEM_MAX]       = { 0 };
    int                 mem_removeRows_[ISAMEM_MAX]  = { 0 };
    int                 mem_selectedRows[ISAMEM_MAX] = { 0 };

    for (uint8_t i = 0; i < ISAMEM_MAX; ++i) {
        scMemExpCard[i]->removeRows();
        mem_cbox[i]        = findChild<QComboBox *>(QString("comboBoxMemExpCard%1").arg(i + 1));
        mem_models[i]      = mem_cbox[i]->model();
        mem_removeRows_[i] = mem_models[i]->rowCount();
    }

    static const QVector<Models::Device> none;
    const auto &mem_cards = mca_bus ? Models::Devices(mcamem_get_device, mcamem_get_internal_name,
                                                      [](int c) -> int { return device_available(mcamem_get_device(c)); }, 0)
                          : isa_bus ? Models::Devices(isamem_get_device, isamem_get_internal_name,
                                                      [](int c) -> int { return device_available(isamem_get_device(c)); }, 0)
                                    : none;

    std::vector<Models::Batch> mem_rows(mem_models, mem_models + ISAMEM_MAX);
    for (const auto &card : mem_cards) {
        if (card.available && device_is_valid(card.dev, machineId)) {
            for (uint8_t i = 0; i < ISAMEM_MAX; ++i) {
                int row = mem_rows[i].add(card.name, card.id);
                scMemExpCard[i]->addDevice(card.dev, card.name);

                if (card.id == preferredMemoryCards[i])
                    mem_selectedRows[i] = row - mem_removeRows_[i];
            }
        }
    }

    for (uint8_t i = 0; i < ISAMEM_MAX; ++i) {
        const QSignalBlocker signalsBlocked(mem_cbox[i]);
        mem_rows[i].commit();
        mem_models[i]->removeRows(0, mem_removeRows_[i]);
        mem_cbox[i]->setEnabled(mem_models[i]->rowCount() > 1);
        mem_cbox[i]->setCurrentIndex(mem_selectedRows[i]);
        const int type = mem_cbox[i]->currentData().toInt();
        const bool hasConfig = mca_bus ? mcamem_has_config(type) != 0 : isamem_has_config(type) != 0;
        findChild<QPushButton *>(QString("pushButtonConfigureMemExpCard%1").arg(i + 1))->setEnabled((mca_bus || isa_bus) && hasConfig);
    }

    // ISA ROM Expansion Cards
    QComboBox          *isarom_cbox[ISAROM_MAX]         = { 0 };
    QAbstractItemModel *isarom_models[ISAROM_MAX]       = { 0 };
    int                 isarom_removeRows_[ISAROM_MAX]  = { 0 };
    int                 isarom_selectedRows[ISAROM_MAX] = { 0 };
    int                 preferredRomCards[ISAROM_MAX];

    for (uint8_t i = 0; i < ISAROM_MAX; ++i) {
        scIsaRomCard[i]->removeRows();
        isarom_cbox[i]        = findChild<QComboBox *>(QString("comboBoxIsaRomCard%1").arg(i + 1));
        const QVariant current = isarom_cbox[i]->currentData();
        preferredRomCards[i] = current.isValid() ? current.toInt() : isarom_type[i];
        isarom_models[i]      = isarom_cbox[i]->model();
        isarom_removeRows_[i] = isarom_models[i]->rowCount();
    }

    std::vector<Models::Batch> isarom_rows(isarom_models, isarom_models + ISAROM_MAX);
    for (const auto &card : Models::Devices(isarom_get_device, isarom_get_internal_name, nullptr, 0)) {
        if (device_is_valid(card.dev, machineId)) {
            for (uint8_t i = 0; i < ISAROM_MAX; ++i) {
                int row = isarom_rows[i].add(card.name, card.id);
                scIsaRomCard[i]->addDevice(card.dev, card.name);

                if (card.id == preferredRomCards[i])
                    isarom_selectedRows[i] = row - isarom_removeRows_[i];
            }
        }
    }

    for (uint8_t i = 0; i < ISAROM_MAX; ++i) {
        const QSignalBlocker signalsBlocked(isarom_cbox[i]);
        isarom_rows[i].commit();
        isarom_models[i]->removeRows(0, isarom_removeRows_[i]);
        isarom_cbox[i]->setEnabled(isarom_models[i]->rowCount() > 1);
        isarom_cbox[i]->setCurrentIndex(isarom_selectedRows[i]);
        const int type = isarom_cbox[i]->currentData().toInt();
        findChild<QPushButton *>(QString("pushButtonConfigureIsaRomCard%1").arg(i + 1))->setEnabled(type != 0 && isarom_has_config(type) && machineHasIsaOrSidecar);
    }
}

int
SettingsOtherPeripherals::changed()
{
    int has_changed = 0;

    has_changed |= (isartc_type            != ui->comboBoxRTC->currentData().toInt());
    has_changed |= isartc_cfg_changed;
    has_changed |= (bugger_enabled         != (ui->checkBoxISABugger->isChecked() ? 1 : 0));
    has_changed |= (postcard_enabled       != (ui->checkBoxPOSTCard->isChecked() ? 1 : 0));
    has_changed |= (unittester_enabled     != (ui->checkBoxUnitTester->isChecked() ? 1 : 0));
    has_changed |= unittester_cfg_changed;
    has_changed |= (softpower_enabled      != (softpower_card_enabled ? 1 : 0));
    has_changed |= softpower_cfg_changed;
    has_changed |= (novell_keycard_enabled != (ui->checkBoxKeyCard->isChecked() ? 1 : 0));
    has_changed |= novell_keycard_cfg_changed;

    for (int i = 0; i < BRIDGE_SLOTS; i++)
        has_changed |= isaBridgeSlotDiffers(i);

    /* Memory expansion boards (shared slots; active family by machine). */
    {
        const bool mca_bus = (machine_has_bus(machineId, MACHINE_BUS_MCA) > 0);

        if (mca_bus || hasIsaOrSidecarBus(machineId)) {
            for (int i = 0; i < ISAMEM_MAX; i++) {
                auto *cbox    = findChild<QComboBox *>(QString("comboBoxMemExpCard%1").arg(i + 1));
                int   cur     = mca_bus ? mcamem_type[i] : isamem_type[i];
                has_changed  |= (cur != cbox->currentData().toInt());
                has_changed  |= memexp_cfg_changed[i];
            }
        }
    }

    /* ISA ROM boards. */
    for (int i = 0; i < ISAROM_MAX; i++) {
        auto *cbox     = findChild<QComboBox *>(QString("comboBoxIsaRomCard%1").arg(i + 1));
        has_changed |= (isarom_type[i]         != cbox->currentData().toInt());
        has_changed |= isarom_cfg_changed[i];
    }

#ifdef USE_VFIO
    has_changed |= vfioChanged();
#endif

    return (has_changed ? (SETTINGS_CHANGED | SETTINGS_REQUIRE_HARD_RESET) : 0) | pcmcia->changed();
}

int
SettingsOtherPeripherals::pcmciaCard(int s) const
{
    return pcmcia->socketCard(s);
}

void
SettingsOtherPeripherals::restore()
{
}

void
SettingsOtherPeripherals::save(int soft)
{
    pcmcia->save(soft);
    if (soft)
        return;

    /* Other peripherals category */
    isartc_type            = ui->comboBoxRTC->currentData().toInt();
    bugger_enabled         = ui->checkBoxISABugger->isChecked() ? 1 : 0;
    postcard_enabled       = ui->checkBoxPOSTCard->isChecked() ? 1 : 0;
    unittester_enabled     = ui->checkBoxUnitTester->isChecked() ? 1 : 0;
    softpower_enabled      = softpower_card_enabled ? 1 : 0;
    novell_keycard_enabled = ui->checkBoxKeyCard->isChecked() ? 1 : 0;

    /* External ISA / PCI bridges. */
    for (int i = 0; i < BRIDGE_SLOTS; i++) {
        char       sec[64];
        const bool pci  = bridgeIsPci(i);
        const int  inst = bridgeInst(i);

        bridgeSection(i, sec, sizeof(sec));
        *bridgeEnabledFlag(i) = isaBridge[i].enabled ? 1 : 0;
        if (!isaBridge[i].enabled) {
            if (pci)
                pci_xbridge_delete_config(inst);
            else
                isa_bridge_delete_config(inst);
        } else {
            if (pci)
                pci_xbridge_seed_defaults(inst);
            else
                isa_bridge_seed_defaults(inst);
            if (!pci) {
                if (isaBridge[i].romEnabled)
                    config_set_int(sec, "rom_enabled", 1);
                else
                    config_delete_var(sec, "rom_enabled");
                if (isaBridge[i].romFile.isEmpty())
                    config_delete_var(sec, "rom_fn");
                else
                    config_set_string(sec, "rom_fn", isaBridge[i].romFile.toUtf8().constData());
            }
            if (isaBridge[i].serverCmd.isEmpty())
                config_delete_var(sec, "server_cmd");
            else
                config_set_string(sec, "server_cmd", isaBridge[i].serverCmd.toUtf8().constData());
            config_set_int(sec, "server_auto", isaBridge[i].serverAuto ? 1 : 0);
            if (isaBridge[i].monitorCmd.isEmpty())
                config_delete_var(sec, "monitor_cmd");
            else
                config_set_string(sec, "monitor_cmd", isaBridge[i].monitorCmd.toUtf8().constData());
            config_set_int(sec, "monitor_auto", isaBridge[i].monitorAuto ? 1 : 0);
        }
        isaBridgeOrig[i]            = isaBridge[i];
        isaBridgeOrig[i].cfgChanged = 0;
        isaBridge[i].cfgChanged     = 0;
    }

    /* Memory expansion boards (shared slots; write the active family and
       clear the inactive one, matching the single-UI layout). */
    {
        const bool mca_bus = (machine_has_bus(machineId, MACHINE_BUS_MCA) > 0);
        const bool isa_bus = !mca_bus && hasIsaOrSidecarBus(machineId);

        for (int i = 0; i < ISAMEM_MAX; i++) {
            int val = (mca_bus || isa_bus) ? findChild<QComboBox *>(QString("comboBoxMemExpCard%1").arg(i + 1))->currentData().toInt() : 0;

            if (mca_bus) {
                mcamem_type[i] = val;
                isamem_type[i] = 0;
            } else {
                isamem_type[i] = val;
                mcamem_type[i] = 0;
            }
        }
    }

    /* ISA ROM boards. */
    for (int i = 0; i < ISAROM_MAX; i++) {
        auto *cbox     = findChild<QComboBox *>(QString("comboBoxIsaRomCard%1").arg(i + 1));
        isarom_type[i] = cbox->currentData().toInt();
    }

#ifdef USE_VFIO
    vfioSave();
#endif
}

void
SettingsOtherPeripherals::on_comboBoxRTC_currentIndexChanged(int index)
{
    if (index < 0)
        return;

    const int type = ui->comboBoxRTC->currentData().toInt();
    ui->pushButtonConfigureRTC->setEnabled((type != 0) && isartc_has_config(type) && hasIsaOrSidecarBus(machineId));
}

void
SettingsOtherPeripherals::on_pushButtonConfigureRTC_clicked()
{
    isartc_cfg_changed |= DeviceConfig::ConfigureDevice(isartc_get_device(ui->comboBoxRTC->currentData().toInt()));
}

/* Shared memory-expansion slot helpers: resolve the board device and its
   config capability from the machine's active bus family (MCA or ISA). */
static const device_t *
memexp_slot_device(int idx, bool mca_bus)
{
    return mca_bus ? mcamem_get_device(idx) : isamem_get_device(idx);
}

static int
memexp_slot_has_config(int idx, bool mca_bus)
{
    return mca_bus ? mcamem_has_config(idx) : isamem_has_config(idx);
}

void
SettingsOtherPeripherals::on_comboBoxMemExpCard1_currentIndexChanged(int index)
{
    if (index < 0)
        return;

    const bool mca_bus = (machine_has_bus(machineId, MACHINE_BUS_MCA) > 0);
    const int  type    = ui->comboBoxMemExpCard1->currentData().toInt();
    ui->pushButtonConfigureMemExpCard1->setEnabled(device_is_valid(memexp_slot_device(type, mca_bus), machineId) && memexp_slot_has_config(type, mca_bus));
}

void
SettingsOtherPeripherals::on_pushButtonConfigureMemExpCard1_clicked()
{
    const bool mca_bus = (machine_has_bus(machineId, MACHINE_BUS_MCA) > 0);
    memexp_cfg_changed[0] |= DeviceConfig::ConfigureDevice(memexp_slot_device(ui->comboBoxMemExpCard1->currentData().toInt(), mca_bus), 1);
}

void
SettingsOtherPeripherals::on_comboBoxMemExpCard2_currentIndexChanged(int index)
{
    if (index < 0)
        return;

    const bool mca_bus = (machine_has_bus(machineId, MACHINE_BUS_MCA) > 0);
    const int  type    = ui->comboBoxMemExpCard2->currentData().toInt();
    ui->pushButtonConfigureMemExpCard2->setEnabled(device_is_valid(memexp_slot_device(type, mca_bus), machineId) && memexp_slot_has_config(type, mca_bus));
}

void
SettingsOtherPeripherals::on_pushButtonConfigureMemExpCard2_clicked()
{
    const bool mca_bus = (machine_has_bus(machineId, MACHINE_BUS_MCA) > 0);
    memexp_cfg_changed[1] |= DeviceConfig::ConfigureDevice(memexp_slot_device(ui->comboBoxMemExpCard2->currentData().toInt(), mca_bus), 2);
}

void
SettingsOtherPeripherals::on_comboBoxMemExpCard3_currentIndexChanged(int index)
{
    if (index < 0)
        return;

    const bool mca_bus = (machine_has_bus(machineId, MACHINE_BUS_MCA) > 0);
    const int  type    = ui->comboBoxMemExpCard3->currentData().toInt();
    ui->pushButtonConfigureMemExpCard3->setEnabled(device_is_valid(memexp_slot_device(type, mca_bus), machineId) && memexp_slot_has_config(type, mca_bus));
}

void
SettingsOtherPeripherals::on_pushButtonConfigureMemExpCard3_clicked()
{
    const bool mca_bus = (machine_has_bus(machineId, MACHINE_BUS_MCA) > 0);
    memexp_cfg_changed[2] |= DeviceConfig::ConfigureDevice(memexp_slot_device(ui->comboBoxMemExpCard3->currentData().toInt(), mca_bus), 3);
}

void
SettingsOtherPeripherals::on_comboBoxMemExpCard4_currentIndexChanged(int index)
{
    if (index < 0)
        return;

    const bool mca_bus = (machine_has_bus(machineId, MACHINE_BUS_MCA) > 0);
    const int  type    = ui->comboBoxMemExpCard4->currentData().toInt();
    ui->pushButtonConfigureMemExpCard4->setEnabled(device_is_valid(memexp_slot_device(type, mca_bus), machineId) && memexp_slot_has_config(type, mca_bus));
}

void
SettingsOtherPeripherals::on_pushButtonConfigureMemExpCard4_clicked()
{
    const bool mca_bus = (machine_has_bus(machineId, MACHINE_BUS_MCA) > 0);
    memexp_cfg_changed[3] |= DeviceConfig::ConfigureDevice(memexp_slot_device(ui->comboBoxMemExpCard4->currentData().toInt(), mca_bus), 4);
}

void
SettingsOtherPeripherals::on_comboBoxIsaRomCard1_currentIndexChanged(int index)
{
    if (index < 0)
        return;

    const int type = ui->comboBoxIsaRomCard1->currentData().toInt();
    ui->pushButtonConfigureIsaRomCard1->setEnabled((type != 0) && isarom_has_config(type) && hasIsaOrSidecarBus(machineId));
}

void
SettingsOtherPeripherals::on_pushButtonConfigureIsaRomCard1_clicked()
{
    isarom_cfg_changed[0] |= DeviceConfig::ConfigureDevice(isarom_get_device(ui->comboBoxIsaRomCard1->currentData().toInt()), 1);
}

void
SettingsOtherPeripherals::on_comboBoxIsaRomCard2_currentIndexChanged(int index)
{
    if (index < 0)
        return;

    const int type = ui->comboBoxIsaRomCard2->currentData().toInt();
    ui->pushButtonConfigureIsaRomCard2->setEnabled((type != 0) && isarom_has_config(type) && hasIsaOrSidecarBus(machineId));
}

void
SettingsOtherPeripherals::on_pushButtonConfigureIsaRomCard2_clicked()
{
    isarom_cfg_changed[1] |= DeviceConfig::ConfigureDevice(isarom_get_device(ui->comboBoxIsaRomCard2->currentData().toInt()), 2);
}

void
SettingsOtherPeripherals::on_comboBoxIsaRomCard3_currentIndexChanged(int index)
{
    if (index < 0)
        return;

    const int type = ui->comboBoxIsaRomCard3->currentData().toInt();
    ui->pushButtonConfigureIsaRomCard3->setEnabled((type != 0) && isarom_has_config(type) && hasIsaOrSidecarBus(machineId));
}

void
SettingsOtherPeripherals::on_pushButtonConfigureIsaRomCard3_clicked()
{
    isarom_cfg_changed[2] |= DeviceConfig::ConfigureDevice(isarom_get_device(ui->comboBoxIsaRomCard3->currentData().toInt()), 3);
}

void
SettingsOtherPeripherals::on_comboBoxIsaRomCard4_currentIndexChanged(int index)
{
    if (index < 0)
        return;

    const int type = ui->comboBoxIsaRomCard4->currentData().toInt();
    ui->pushButtonConfigureIsaRomCard4->setEnabled((type != 0) && isarom_has_config(type) && hasIsaOrSidecarBus(machineId));
}

void
SettingsOtherPeripherals::on_pushButtonConfigureIsaRomCard4_clicked()
{
    isarom_cfg_changed[3] |= DeviceConfig::ConfigureDevice(isarom_get_device(ui->comboBoxIsaRomCard4->currentData().toInt()), 4);
}

void
SettingsOtherPeripherals::on_checkBoxUnitTester_stateChanged(int arg1)
{
    ui->pushButtonConfigureUT->setEnabled(arg1 != 0);
}

void
SettingsOtherPeripherals::on_pushButtonConfigureUT_clicked()
{
    unittester_cfg_changed |= DeviceConfig::ConfigureDevice(&unittester_device);
}

void
SettingsOtherPeripherals::on_checkBoxSoftPower_stateChanged(int arg1)
{
    const bool optionalCard = (machines[machineId].init != machine_ibm5140_init) &&
                              (machine_has_bus(machineId, MACHINE_BUS_ISA) > 0);
    if (optionalCard)
        softpower_card_enabled = arg1 != 0;
    ui->pushButtonConfigureSoftPower->setEnabled(optionalCard && (arg1 != 0));
}

void
SettingsOtherPeripherals::on_pushButtonConfigureSoftPower_clicked()
{
    softpower_cfg_changed |= DeviceConfig::ConfigureDevice(&softpower_device);
}

void
SettingsOtherPeripherals::on_checkBoxKeyCard_stateChanged(int arg1)
{
    ui->pushButtonConfigureKeyCard->setEnabled(arg1 != 0);
}

void
SettingsOtherPeripherals::on_pushButtonConfigureKeyCard_clicked()
{
    novell_keycard_cfg_changed |= DeviceConfig::ConfigureDevice(&novell_keycard_device);
}

/* ---- External ISA/PCI Bridge tab ------------------------------------ */

void
SettingsOtherPeripherals::isaBridgeLoad()
{
    for (int i = 0; i < BRIDGE_SLOTS; i++) {
        char sec[64];

        bridgeSection(i, sec, sizeof(sec));
        isaBridge[i].enabled     = *bridgeEnabledFlag(i) != 0;
        isaBridge[i].romEnabled  = config_get_int(sec, "rom_enabled", 0) != 0;
        isaBridge[i].romFile     = QString::fromUtf8(config_get_string(sec, "rom_fn", ""));
        isaBridge[i].serverCmd   = QString::fromUtf8(config_get_string(sec, "server_cmd", ""));
        isaBridge[i].serverAuto  = config_get_int(sec, "server_auto", 0) != 0;
        isaBridge[i].monitorCmd  = QString::fromUtf8(config_get_string(sec, "monitor_cmd", ""));
        isaBridge[i].monitorAuto = config_get_int(sec, "monitor_auto", 0) != 0;
        isaBridge[i].cfgChanged  = 0;
        isaBridgeOrig[i]         = isaBridge[i];
    }
}

int
SettingsOtherPeripherals::isaBridgeCurrentSlot() const
{
    const auto *item = ui->listIsaBridges->currentItem();

    return item ? item->data(Qt::UserRole).toInt() : -1;
}

bool
SettingsOtherPeripherals::isaBridgeSlotDiffers(int slot) const
{
    const IsaBridgeSlot &cur  = isaBridge[slot];
    const IsaBridgeSlot &orig = isaBridgeOrig[slot];

    if (cur.enabled != orig.enabled)
        return true;
    if (!cur.enabled)
        return false;
    return cur.cfgChanged || (cur.romEnabled != orig.romEnabled) || (cur.romFile != orig.romFile)
        || (cur.serverCmd != orig.serverCmd) || (cur.serverAuto != orig.serverAuto)
        || (cur.monitorCmd != orig.monitorCmd) || (cur.monitorAuto != orig.monitorAuto);
}

/* One line per fitted bridge: enough to tell them apart at a glance. */
void
SettingsOtherPeripherals::isaBridgeRefreshList(int selectSlot)
{
    int keep = (selectSlot >= 0) ? selectSlot : isaBridgeCurrentSlot();
    int row  = -1;
    int used[2] = { 0, 0 };

    isaBridgeUpdating = true;
    ui->listIsaBridges->clear();
    for (int i = 0; i < BRIDGE_SLOTS; i++) {
        char          sec[64];
        const bool    pci = bridgeIsPci(i);
        const QString shm = [&] {
            bridgeSection(i, sec, sizeof(sec));
            return QString::fromUtf8(config_get_string(sec, "shm_path", ""));
        }();
        QString text;

        if (!isaBridge[i].enabled)
            continue;
        used[pci ? 1 : 0]++;
        if (pci) {
            text = tr("PCI #%1   %2")
                       .arg(bridgeInst(i))
                       .arg(shm.isEmpty() ? QString("/dev/shm/pcibridge%1").arg(bridgeInst(i)) : shm);
        } else {
            const int base = config_get_hex16(sec, "base", 0x300);
            const int irq  = config_get_int(sec, "irq", 5);

            text = tr("ISA #%1   I/O %2h   %3   %4")
                       .arg(bridgeInst(i))
                       .arg(QString::number(base, 16).toUpper().rightJustified(3, QChar('0')))
                       .arg(irq ? tr("IRQ %1").arg(irq) : tr("no IRQ"))
                       .arg(shm.isEmpty() ? QString("/dev/shm/isabridge%1").arg(bridgeInst(i)) : shm);
        }
        auto *item = new QListWidgetItem(text, ui->listIsaBridges);
        item->setData(Qt::UserRole, i);
        if (i == keep)
            row = ui->listIsaBridges->count() - 1;
    }
    if ((row < 0) && (ui->listIsaBridges->count() > 0))
        row = 0;
    ui->listIsaBridges->setCurrentRow(row);
    isaBridgeUpdating = false;

    ui->pushButtonIsaBridgeNew->setEnabled((used[0] < ISA_BRIDGE_MAX) && (machine_has_bus(machineId, MACHINE_BUS_ISA) > 0));
    ui->pushButtonPciBridgeNew->setEnabled((used[1] < PCI_XBRIDGE_MAX) && (machine_has_bus(machineId, MACHINE_BUS_PCI) > 0));
    isaBridgeShowSelected();
}

void
SettingsOtherPeripherals::isaBridgeShowSelected()
{
    const int  s  = isaBridgeCurrentSlot();
    const bool on = (s >= 0);

    isaBridgeUpdating = true;
    ui->pushButtonIsaBridgeRemove->setEnabled(on);
    ui->groupBoxIsaBridgeSel->setEnabled(on);
    const bool isa = on && !bridgeIsPci(s);
    ui->pushButtonConfigureIsaBridge->setEnabled(isa);
    ui->checkBoxIsaBridgeRom->setEnabled(isa);
    ui->checkBoxIsaBridgeRom->setChecked(isa && isaBridge[s].romEnabled);
    ui->fileFieldIsaBridgeRom->setFileName(isa ? isaBridge[s].romFile : QString());
    ui->fileFieldIsaBridgeRom->setEnabled(isa && isaBridge[s].romEnabled);
    ui->lineEditIsaBridgeServer->setText(on ? isaBridge[s].serverCmd : QString());
    ui->checkBoxIsaBridgeServerAuto->setChecked(on && isaBridge[s].serverAuto);
    ui->pushButtonIsaBridgeServer->setEnabled(on);
    ui->lineEditIsaBridgeMonitor->setText(on ? isaBridge[s].monitorCmd : QString());
    ui->checkBoxIsaBridgeMonitorAuto->setChecked(on && isaBridge[s].monitorAuto);
    ui->pushButtonIsaBridgeMonitor->setEnabled(on);
    isaBridgeUpdating = false;
}

/* Running / stopped state next to each Launch button. */
void
SettingsOtherPeripherals::isaBridgeUpdateStatus()
{
    const int s = isaBridgeCurrentSlot();

    auto show = [](QLabel *label, int st, bool haveCmd) {
        static const char *const text[] = { QT_TR_NOOP("Stopped"), QT_TR_NOOP("Running"),
                                            QT_TR_NOOP("Running"),
                                            QT_TR_NOOP("Device already connected") };
        static const char *const color[] = { "", "green", "green", "darkorange" };

        if (st < 0 || st > 3)
            st = 0;
        label->setText(haveCmd || st ? tr(text[st]) : QString());
        label->setStyleSheet(*color[st] ? QString("color: %1").arg(color[st]) : QString());
    };

    if (s < 0) {
        show(ui->labelIsaBridgeServerStatus, 0, false);
        show(ui->labelIsaBridgeMonitorStatus, 0, false);
        return;
    }
    const bool pci = bridgeIsPci(s);
    const int  n   = bridgeInst(s);

    show(ui->labelIsaBridgeServerStatus,
         pci ? pci_xbridge_prog_status(n, 0, isaBridge[s].serverCmd.toUtf8().constData())
             : isa_bridge_prog_status(n, 0, isaBridge[s].serverCmd.toUtf8().constData()),
         !isaBridge[s].serverCmd.isEmpty());
    show(ui->labelIsaBridgeMonitorStatus,
         pci ? pci_xbridge_prog_status(n, 1, isaBridge[s].monitorCmd.toUtf8().constData())
             : isa_bridge_prog_status(n, 1, isaBridge[s].monitorCmd.toUtf8().constData()),
         !isaBridge[s].monitorCmd.isEmpty());
}

void
SettingsOtherPeripherals::on_listIsaBridges_currentRowChanged(int row)
{
    Q_UNUSED(row);
    if (!isaBridgeUpdating)
        isaBridgeShowSelected();
}

/* Fit the first free bridge among slots [first, first + count). */
void
SettingsOtherPeripherals::isaBridgeNewSlot(int first, int count)
{
    for (int i = first; i < first + count; i++) {
        if (isaBridge[i].enabled)
            continue;
        isaBridge[i]         = IsaBridgeSlot();
        isaBridge[i].enabled = true;
        /* Own I/O base, window, IRQ and shm file from the start, so the
           new entry doesn't land on top of the others. */
        if (bridgeIsPci(i))
            pci_xbridge_seed_defaults(bridgeInst(i));
        else
            isa_bridge_seed_defaults(bridgeInst(i));
        isaBridgeRefreshList(i);
        return;
    }
}

void
SettingsOtherPeripherals::on_pushButtonIsaBridgeNew_clicked()
{
    isaBridgeNewSlot(0, ISA_BRIDGE_MAX);
}

void
SettingsOtherPeripherals::on_pushButtonPciBridgeNew_clicked()
{
    isaBridgeNewSlot(ISA_BRIDGE_MAX, PCI_XBRIDGE_MAX);
}

void
SettingsOtherPeripherals::on_pushButtonIsaBridgeRemove_clicked()
{
    const int s = isaBridgeCurrentSlot();

    if (s < 0)
        return;
    isaBridge[s].enabled = false;
    isaBridgeRefreshList(-1);
}

void
SettingsOtherPeripherals::on_pushButtonConfigureIsaBridge_clicked()
{
    const int s = isaBridgeCurrentSlot();

    if (s < 0)
        return;
    if (bridgeIsPci(s))
        return;
    isaBridge[s].cfgChanged |= DeviceConfig::ConfigureDevice(&isa_bridge_device, s + 1);
    isaBridgeRefreshList(s);
}

void
SettingsOtherPeripherals::on_checkBoxIsaBridgeRom_stateChanged(int arg1)
{
    const int s = isaBridgeCurrentSlot();

    ui->fileFieldIsaBridgeRom->setEnabled((s >= 0) && (arg1 != 0));
    if (!isaBridgeUpdating && (s >= 0))
        isaBridge[s].romEnabled = (arg1 != 0);
}

void
SettingsOtherPeripherals::on_pushButtonIsaBridgeServer_clicked()
{
    const int s = isaBridgeCurrentSlot();
    char      sec[64];

    if (s < 0)
        return;
    bridgeSection(s, sec, sizeof(sec));
    config_set_string(sec, "server_cmd", isaBridge[s].serverCmd.toUtf8().constData());
    if (bridgeIsPci(s))
        pci_xbridge_launch_server(bridgeInst(s));
    else
        isa_bridge_launch_server(bridgeInst(s));
    isaBridgeUpdateStatus();
}

void
SettingsOtherPeripherals::on_pushButtonIsaBridgeMonitor_clicked()
{
    const int s = isaBridgeCurrentSlot();
    char      sec[64];

    if (s < 0)
        return;
    /* The launcher reads the command from the slot's config section. */
    bridgeSection(s, sec, sizeof(sec));
    config_set_string(sec, "monitor_cmd", isaBridge[s].monitorCmd.toUtf8().constData());
    if (bridgeIsPci(s))
        pci_xbridge_launch_monitor(bridgeInst(s));
    else
        isa_bridge_launch_monitor(bridgeInst(s));
    isaBridgeUpdateStatus();
}

#ifdef USE_VFIO
/* List every device in an IOMMU group, by group. */
void
SettingsOtherPeripherals::vfioEnumerate()
{
    struct Device {
        int     group;
        QString location;
        QString id;
    };
    QList<Device> devices;

    const QDir groupsDir(iommuGroupsPath);
    for (const auto &groupName : groupsDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool      ok;
        const int group = groupName.toInt(&ok);
        if (!ok)
            continue;

        const QDir devicesDir(groupsDir.filePath(groupName % QStringLiteral("/devices")));
        for (const auto &location : devicesDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QString path = devicesDir.filePath(location);
            devices.append({ group, location,
                             readSysfsId(path % QStringLiteral("/vendor")) % ':' % readSysfsId(path % QStringLiteral("/device")) });
        }
    }

    std::sort(devices.begin(), devices.end(), [](const Device &a, const Device &b) {
        return (a.group != b.group) ? (a.group < b.group) : (a.location < b.location);
    });

    for (const auto &device : devices)
        appendDevice(vfioModel, device.group, device.location, device.id);

    if (devices.isEmpty()) {
        const auto warning_icon = QIcon(":/misc/qt/icons/warning.ico");
        ui->labelVFIONoGroupsIcon->setPixmap(warning_icon.pixmap(warning_icon.actualSize(QSize(16, 16))));
    }
    ui->vfioNoGroupsWarning->setVisible(devices.isEmpty());
}

/* Name the devices from one lspci call, in the background. */
void
SettingsOtherPeripherals::vfioRequestNames()
{
    if (vfioNamesRequested)
        return;
    vfioNamesRequested = true;

    auto *lspci   = new QProcess(this);
    auto *timeout = new QTimer(lspci);
    vfioLspci     = lspci;
    timeout->setSingleShot(true);
    connect(timeout, &QTimer::timeout, lspci, &QProcess::kill);

    /* A killed or failed lspci names the devices it got to, if any. */
    auto done = [this, lspci] {
        QHash<QString, QString> names;
        const auto lines = QString::fromLocal8Bit(lspci->readAllStandardOutput()).split('\n');
        for (const auto &line : lines) {
            const int space = line.indexOf(' ');
            if (space > 0)
                names.insert(line.left(space), line.mid(space + 1).trimmed());
        }
        vfioSetNames(names);
        vfioLspci = nullptr;
        lspci->deleteLater();
    };
    connect(lspci, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this, done);
    connect(lspci, &QProcess::errorOccurred, this, [done](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            done();
    });

    lspci->start(QStringLiteral("lspci"), { QStringLiteral("-D") });
    timeout->start(5000);
}

/* The IDs go after the name, as lspci -nn puts them, but without the class code. */
void
SettingsOtherPeripherals::vfioSetNames(const QHash<QString, QString> &names)
{
    for (int row = 0; row < vfioModel->rowCount(); row++) {
        const QModelIndex index = vfioModel->index(row, ColumnCheck);
        if (index.data(GroupRole).toInt() < 0)
            continue;

        const QString name = names.value(index.siblingAtColumn(ColumnLocation).data().toString(), tr("Unknown device"));
        vfioModel->setData(index.siblingAtColumn(ColumnName), QString(name % QStringLiteral(" [") % index.data(IDRole).toString() % ']'));
    }

    ui->treeViewVFIO->resizeColumnToContents(ColumnName);
}

/* Check the configured devices, adding the ones not found at the end. */
void
SettingsOtherPeripherals::vfioRestore()
{
    /* A device no longer passed through keeps its ROM file in the
       configuration, for when it is again. */
    for (int row = 0; row < vfioModel->rowCount(); row++) {
        const QModelIndex index    = vfioModel->index(row, ColumnCheck);
        const QString     location = index.siblingAtColumn(ColumnLocation).data().toString();
        const QString     romFile  = QString::fromUtf8(config_get_string("VFIO", (location % QStringLiteral("_rom_fn")).toUtf8().constData(), (char *) ""));
        const int         enable   = config_get_int("VFIO", (location % QStringLiteral("_rom_enable")).toUtf8().constData(), !romFile.isEmpty());
        vfioModel->setData(index, enable != 0, ROMEnabledRole);
        vfioModel->setData(index, romFile, ROMFileRole);
    }

    for (int i = 0; (i < VFIO_DEVICE_MAX) && vfio_device_conf[i].location[0]; i++) {
        const QString location = normalizedLocation(vfio_device_conf[i].location);

        QModelIndex     index;
        QModelIndexList matches;
        if (vfioModel->rowCount() > 0)
            matches = vfioModel->match(vfioModel->index(0, ColumnLocation), Qt::DisplayRole, location, 1, Qt::MatchExactly);
        if (matches.isEmpty())
            index = appendDevice(vfioModel, -1, location, QString(), tr("Unknown device"));
        else
            index = matches.first().siblingAtColumn(ColumnCheck);

        vfioModel->setData(index, static_cast<int>(Qt::Checked), Qt::CheckStateRole);
        vfioModel->setData(index, vfio_device_conf[i].rom_enable != 0, ROMEnabledRole);
        vfioModel->setData(index, QString(vfio_device_conf[i].rom_fn), ROMFileRole);
    }
}

SettingsOtherPeripherals::VFIODeviceList
SettingsOtherPeripherals::vfioSelectedDevices() const
{
    VFIODeviceList devices;

    for (int row = 0; row < vfioModel->rowCount(); row++) {
        const QModelIndex index = vfioModel->index(row, ColumnCheck);
        if (index.data(Qt::CheckStateRole).toInt() != Qt::Checked)
            continue;

        devices.append({ index.siblingAtColumn(ColumnLocation).data().toString(),
                         index.data(ROMEnabledRole).toBool(), index.data(ROMFileRole).toString() });
    }

    return devices;
}

int
SettingsOtherPeripherals::vfioChanged() const
{
    VFIODeviceList current;
    for (int i = 0; (i < VFIO_DEVICE_MAX) && vfio_device_conf[i].location[0]; i++)
        current.append({ normalizedLocation(vfio_device_conf[i].location),
                         vfio_device_conf[i].rom_enable != 0, QString(vfio_device_conf[i].rom_fn) });

    /* The order the devices are listed in is not a change. */
    VFIODeviceList selected = vfioSelectedDevices();
    std::sort(current.begin(), current.end());
    std::sort(selected.begin(), selected.end());

    return (current != selected) ? (SETTINGS_CHANGED | SETTINGS_REQUIRE_HARD_RESET) : 0;
}

void
SettingsOtherPeripherals::vfioSave()
{
    memset(vfio_device_conf, 0, sizeof(vfio_device_conf));

    int i = 0;
    for (const auto &[location, romEnabled, romFile] : vfioSelectedDevices()) {
        if (i >= VFIO_DEVICE_MAX)
            break;
        strncpy(vfio_device_conf[i].location, location.toUtf8().constData(), sizeof(vfio_device_conf[i].location) - 1);
        strncpy(vfio_device_conf[i].rom_fn, romFile.toUtf8().constData(), sizeof(vfio_device_conf[i].rom_fn) - 1);
        vfio_device_conf[i].rom_enable = romEnabled;
        i++;
    }

    /* config.c saves the custom ROM of the devices passed through, and
       this one the others' for when they are again. */
    for (int row = 0; row < vfioModel->rowCount(); row++) {
        const QModelIndex index = vfioModel->index(row, ColumnCheck);
        if (index.data(Qt::CheckStateRole).toInt() != Qt::Checked)
            config_save_vfio_rom(index.siblingAtColumn(ColumnLocation).data().toString().toUtf8().constData(),
                                 index.data(ROMFileRole).toString().toUtf8().constData(), index.data(ROMEnabledRole).toBool());
    }
}

/* The custom ROM applies to the selected device, if it is passed through. */
void
SettingsOtherPeripherals::vfioUpdateControls()
{
    const QModelIndex index   = ui->treeViewVFIO->currentIndex().siblingAtColumn(ColumnCheck);
    const bool        enabled = index.isValid() && (index.data(Qt::CheckStateRole).toInt() == Qt::Checked);

    vfioUpdating = true;
    ui->checkBoxVFIOCustomROM->setChecked(index.isValid() && index.data(ROMEnabledRole).toBool());
    const QString romFile = index.isValid() ? index.data(ROMFileRole).toString() : QString();
    if (ui->fileFieldVFIOROM->fileName() != romFile)
        ui->fileFieldVFIOROM->setFileName(romFile);
    vfioUpdating = false;

    ui->checkBoxVFIOCustomROM->setEnabled(enabled);
    ui->fileFieldVFIOROM->setEnabled(enabled && ui->checkBoxVFIOCustomROM->isChecked());
}
#endif
