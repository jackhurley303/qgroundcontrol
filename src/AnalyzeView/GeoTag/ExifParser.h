#pragma once

#include "GeoTagData.h"

class QByteArray;

namespace ExifParser {

QDateTime readTime(const QByteArray& buf);
/// Read the GPS position. Its altitude is NaN when the image holds none.
/// @return Invalid coordinate when the image holds no complete GPS position
QGeoCoordinate readCoordinate(const QByteArray& buf);
bool write(QByteArray& buf, const GeoTagData& geotag);

}  // namespace ExifParser
