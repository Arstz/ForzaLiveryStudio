#pragma once

#include "model_geometry.h"

#include <QHash>
#include <vector>

namespace gui {

using CarPaintBindings = QHash<quint64, std::vector<quint64>>;

CarPaintBindings carPaintableBindings(const fls::CarModel &model, int lodIndex,
                                     const QHash<int, int> &partSelections);

} // namespace gui
