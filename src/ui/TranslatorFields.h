#pragma once

#include "core/Export.h"
#include "io/FileTranslators.h"
#include "ui/FileDialog.h"

#include <map>
#include <memory>
#include <string>

namespace lila::ui
{
/**
 * What the Open and Import dialogs ask about the picked file (io::translators::Operation::dialogFlags), such as how much of a
 * USD file to load. Pass fields() to a fileDialog::FileFieldsScope, then optionsFor() each chosen file. Every dialog starts
 * from the translator's own values.
 */
class LILA_UI_API TranslatorFields
{
public:
    explicit TranslatorFields(io::translators::Op op);

    QList<fileDialog::FileField> fields() const;
    /** The chosen flags for a file, as io::translators::run takes them. */
    nlohmann::json optionsFor(const QString& file) const;

private:
    io::translators::Op mOp;
    /** Translator id to its flags; shared with the fields, which write to it. */
    std::shared_ptr<std::map<std::string, nlohmann::json>> mChosen;
};
} // namespace lila::ui
