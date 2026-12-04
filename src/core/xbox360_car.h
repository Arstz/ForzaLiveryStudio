#pragma once

#include "model_geometry.h"

namespace fls {

class CarAssetIndex;
struct WheelSizing;

bool isXbox360CarBin(const QByteArray &bytes);
CarModel loadXbox360Car(const QByteArray &bytes, const QString &path,
                       const CarAssetIndex &assets, const WheelSizing &wheels,
                       const QString &resourceSource, QString *error);
void loadXbox360CarTextures(CarModel &car, const CarAssetIndex &assets, const QString &resourceSource);

} // namespace fls
