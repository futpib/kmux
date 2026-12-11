/*
    SPDX-FileCopyrightText: 2026 Konsole contributors

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "TmuxFormatSpec.h"

#include <QRandomGenerator>

namespace Konsole
{

namespace
{
QString makeBoundary(QLatin1String role, quint32 nonce)
{
    // Printable ASCII only, no `#` (tmux's format-string escape char) and no
    // quote/backslash that could clash with the surrounding `-F "..."`. Long
    // enough that even a one-byte mutation in transit can't accidentally
    // produce a substring that splits a record.
    return QStringLiteral("__KMUX_%1_%2__").arg(role).arg(nonce, 8, 16, QLatin1Char('0'));
}
} // namespace

TmuxFormatSpec::TmuxFormatSpec(QStringList fieldNames)
    : _fields(std::make_shared<const QStringList>(std::move(fieldNames)))
{
    auto *rng = QRandomGenerator::system();
    _fieldSep = makeBoundary(QLatin1String("FS"), rng->generate());
    _recordSep = makeBoundary(QLatin1String("RS"), rng->generate());
}

QString TmuxFormatSpec::tmuxFormatString() const
{
    QString s;
    for (int i = 0; i < _fields->size(); ++i) {
        if (i > 0) {
            s += _fieldSep;
        }
        s += QStringLiteral("#{") + _fields->at(i) + QLatin1Char('}');
    }
    // Explicit record terminator — don't rely on tmux's automatic `\n` after
    // each format result, since field values may legitimately contain newlines.
    s += _recordSep;
    return s;
}

QList<TmuxFormatSpec::Row> TmuxFormatSpec::parseRows(const QString &response) const
{
    QList<Row> rows;
    if (_fields->isEmpty()) {
        return rows;
    }
    // Every valid record is terminated by _recordSep. The trailing slice after
    // the final _recordSep is only tmux's trailing newline (or empty).
    const QStringList records = response.split(_recordSep);
    const int recordCount = records.size() - 1;
    for (int i = 0; i < recordCount; ++i) {
        QString rec = records[i];
        // tmux appends `\n` (or `\r\n`) after each `-F` result, which lands at
        // the start of the *next* record after splitting on `_recordSep`.
        // Strip only that single delimiter newline so legitimate leading/trailing
        // newlines inside field values are preserved.
        if (i > 0) {
            if (rec.startsWith(QLatin1String("\r\n"))) {
                rec.remove(0, 2);
            } else if (rec.startsWith(QLatin1Char('\n'))) {
                rec.remove(0, 1);
            }
        }
        QStringList values = rec.split(_fieldSep);
        if (values.size() != _fields->size()) {
            continue;
        }
        Row row;
        row._fields = _fields;
        row._values = std::move(values);
        rows.append(std::move(row));
    }
    return rows;
}

QString TmuxFormatSpec::Row::value(const QString &fieldName) const
{
    if (!_fields) {
        return {};
    }
    const int idx = _fields->indexOf(fieldName);
    if (idx < 0 || idx >= _values.size()) {
        return {};
    }
    return _values[idx];
}

} // namespace Konsole
