#include "ui/TranslatorFields.h"

#include "ops/CommandOptions.h"
#include "ui/FlagFields.h"

#include <QHBoxLayout>
#include <QWidget>

#include <algorithm>

namespace lila::ui
{
namespace tr = io::translators;

namespace
{
/** Opening a file whose translator only imports runs its import. */
const tr::Operation& operationOf(const tr::FileTranslator& t, tr::Op op)
{
    return op == tr::Op::Open && t.open.supported() ? t.open : t.import;
}

const tr::FileTranslator* translatorOf(tr::Op op, const QString& file) { return tr::forPath(op, std::filesystem::path(file.toStdWString())); }
} // namespace

TranslatorFields::TranslatorFields(tr::Op op) : mOp(op), mChosen(std::make_shared<std::map<std::string, nlohmann::json>>())
{
    for (const tr::FileTranslator* t : tr::supporting(op))
        if (const tr::Operation& o = operationOf(*t, op); !o.dialogFlags.empty())
        {
            nlohmann::json& chosen = (*mChosen)[t->id] = nlohmann::json::object();
            for (const std::string& flag : o.dialogFlags)
                if (o.flags.contains(flag))
                    chosen[flag] = o.flags[flag];
        }
}

QList<fileDialog::FileField> TranslatorFields::fields() const
{
    QList<fileDialog::FileField> out;
    for (const auto& [id, chosen] : *mChosen)
    {
        const auto shown = [op = mOp, id](const QString& file) {
            const tr::FileTranslator* t = translatorOf(op, file);
            return t && t->id == id;
        };
        const auto make = [op = mOp, id, all = mChosen](QWidget* parent) {
            auto* row = new QWidget(parent);
            auto* line = new QHBoxLayout(row);
            line->setContentsMargins(0, 0, 0, 0);
            const tr::FileTranslator* t = tr::find(id);
            if (!t)
                return row;
            const tr::Operation& o = operationOf(*t, op);
            for (const ops::options::Field& f : ops::options::fields(o.command))
            {
                if (std::ranges::find(o.dialogFlags, f.flag) == o.dialogFlags.end())
                    continue;
                nlohmann::json& values = (*all)[id];
                const FlagFieldWidgets w =
                    makeFlagField(f, values.value(f.flag, f.defaultValue), [all, id, flag = f.flag](const nlohmann::json& v) { (*all)[id][flag] = v; }, row);
                if (w.label)
                    line->addWidget(w.label);
                line->addWidget(w.field);
            }
            return row;
        };
        out.append({shown, make});
    }
    return out;
}

nlohmann::json TranslatorFields::optionsFor(const QString& file) const
{
    const tr::FileTranslator* t = translatorOf(mOp, file);
    const auto it = t ? mChosen->find(t->id) : mChosen->end();
    return it == mChosen->end() ? nlohmann::json::object() : it->second;
}
} // namespace lila::ui
