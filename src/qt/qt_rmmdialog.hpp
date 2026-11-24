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
#ifndef QT_RMMDIALOG_HPP
#define QT_RMMDIALOG_HPP

#include <QDialog>

class QLineEdit;
class QSpinBox;
class QCheckBox;

class RmmDialog : public QDialog {
    Q_OBJECT

public:
    explicit RmmDialog(QWidget *parent = nullptr);

private slots:
    void accept() override;

private:
    QLineEdit *listenAddr;
    QSpinBox  *port;
    QLineEdit *allowAddr;
    QLineEdit *allowMask;
    QCheckBox *pauseOnConnect;
    QCheckBox *stickyPause;
};

#endif
