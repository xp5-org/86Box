/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Remote machine monitor settings dialog (Tools menu).
 */
#include "qt_rmmdialog.hpp"

#ifdef USE_RMM

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QSpinBox>
#include <QVBoxLayout>

extern "C" {
#include <86box/86box.h>
#include <86box/config.h>
#include <86box/rmm.h>
}

RmmDialog::RmmDialog(QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(tr("Remote monitor"));

    listenAddr = new QLineEdit(QString::fromUtf8(rmm_listen_addr), this);
    listenAddr->setPlaceholderText("127.0.0.1");
    listenAddr->setToolTip(tr("IPv4 address to listen on. 127.0.0.1 = this host only, 0.0.0.0 = every interface."));

    port = new QSpinBox(this);
    port->setRange(0, 65535);
    port->setSpecialValueText(tr("0 (off)"));
    port->setValue(rmm_port);

    allowAddr = new QLineEdit(QString::fromUtf8(rmm_allow_addr), this);
    allowAddr->setPlaceholderText(tr("any host"));
    allowMask = new QLineEdit(QString::fromUtf8(rmm_allow_mask), this);
    allowMask->setPlaceholderText("255.255.255.255");
    allowMask->setToolTip(tr("Dotted mask (255.255.255.0) or prefix length (24). Empty = exactly the address above."));

    pauseOnConnect = new QCheckBox(tr("Pause the machine when a client connects"), this);
    pauseOnConnect->setChecked(rmm_pause_on_connect != 0);
    stickyPause = new QCheckBox(tr("Keep the machine paused after the client disconnects"), this);
    stickyPause->setChecked(rmm_sticky_pause != 0);

    auto *listenBox  = new QGroupBox(tr("Listen"), this);
    auto *listenForm = new QFormLayout(listenBox);
    listenForm->addRow(tr("Listen on IP address:"), listenAddr);
    listenForm->addRow(tr("Port:"), port);

    auto *allowBox  = new QGroupBox(tr("Accept connections from (optional)"), this);
    auto *allowForm = new QFormLayout(allowBox);
    allowForm->addRow(tr("Host / network address:"), allowAddr);
    allowForm->addRow(tr("Netmask / prefix:"), allowMask);
    allowForm->addRow(new QLabel(tr("Leave the address empty to accept any host. Loopback is always accepted."), this));

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    auto *layout = new QVBoxLayout(this);
    layout->addWidget(listenBox);
    layout->addWidget(allowBox);
    layout->addWidget(pauseOnConnect);
    layout->addWidget(stickyPause);
    layout->addWidget(new QLabel(tr("Address and port changes take effect the next time 86Box starts."), this));
    layout->addWidget(buttons);
}

void
RmmDialog::accept()
{
    uint32_t tmp;
    QString  la = listenAddr->text().trimmed();
    QString  aa = allowAddr->text().trimmed();
    QString  am = allowMask->text().trimmed();

    if (!la.isEmpty() && !rmm_parse_ipv4(la.toUtf8().constData(), &tmp)) {
        QMessageBox::warning(this, tr("Remote monitor"), tr("The listen address is not a valid IPv4 address."));
        return;
    }
    if (!aa.isEmpty() && !rmm_parse_ipv4(aa.toUtf8().constData(), &tmp)) {
        QMessageBox::warning(this, tr("Remote monitor"), tr("The allowed address is not a valid IPv4 address."));
        return;
    }
    if (!aa.isEmpty() && !am.isEmpty() && !rmm_parse_mask(am.toUtf8().constData(), &tmp)) {
        QMessageBox::warning(this, tr("Remote monitor"), tr("The netmask must be dotted (255.255.255.0) or a prefix length 0-32."));
        return;
    }

    snprintf(rmm_listen_addr, sizeof(rmm_listen_addr), "%s", la.isEmpty() ? "127.0.0.1" : la.toUtf8().constData());
    snprintf(rmm_allow_addr, sizeof(rmm_allow_addr), "%s", aa.toUtf8().constData());
    snprintf(rmm_allow_mask, sizeof(rmm_allow_mask), "%s", aa.isEmpty() ? "" : am.toUtf8().constData());
    rmm_port             = port->value();
    rmm_pause_on_connect = pauseOnConnect->isChecked() ? 1 : 0;
    rmm_sticky_pause     = stickyPause->isChecked() ? 1 : 0;
    config_save();

    QDialog::accept();
}

#endif /* USE_RMM */
