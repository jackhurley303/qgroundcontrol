#include "ExifParser.h"

#include <limits>

#include <QtCore/QByteArray>
#include <QtCore/QDateTime>

#include "ExifUtility.h"
#include "QGCLoggingCategory.h"

QGC_LOGGING_CATEGORY(ExifParserLog, "AnalyzeView.ExifParser")

namespace ExifParser {

namespace {

/// Reads one rational of a GPS entry, with the checks a damaged image needs
/// @return NaN when the entry does not hold it
double readGpsRational(const ExifEntry* entry, unsigned int index, ExifByteOrder order)
{
    constexpr unsigned int rationalSize = 8;
    if (!entry || !entry->data || (entry->format != EXIF_FORMAT_RATIONAL) || (entry->components <= index) || (entry->size < (index + 1) * rationalSize)) {
        return std::numeric_limits<double>::quiet_NaN();
    }

    const ExifRational rational = exif_get_rational(entry->data + (index * rationalSize), order);
    return (rational.denominator == 0) ? std::numeric_limits<double>::quiet_NaN() : (static_cast<double>(rational.numerator) / rational.denominator);
}

/// @return Decimal degrees, NaN when the image holds no complete value
double readGpsDegrees(ExifData* data, int valueTag, int refTag, char positiveRef, char negativeRef)
{
    ExifContent* const gpsIfd = data->ifd[EXIF_IFD_GPS];
    const ExifEntry* const refEntry = exif_content_get_entry(gpsIfd, static_cast<ExifTag>(refTag));
    if (!refEntry || !refEntry->data || (refEntry->size < 1) || ((refEntry->data[0] != positiveRef) && (refEntry->data[0] != negativeRef))) {
        return std::numeric_limits<double>::quiet_NaN();
    }

    const ExifEntry* const valueEntry = exif_content_get_entry(gpsIfd, static_cast<ExifTag>(valueTag));
    const ExifByteOrder order = exif_data_get_byte_order(data);
    const double degrees = readGpsRational(valueEntry, 0, order) + (readGpsRational(valueEntry, 1, order) / 60.0) + (readGpsRational(valueEntry, 2, order) / 3600.0);
    return (refEntry->data[0] == negativeRef) ? -degrees : degrees;
}

}  // namespace

QDateTime readTime(const QByteArray& buffer)
{
    ExifData* data = ExifUtility::loadFromBuffer(buffer);
    if (!data) {
        qCWarning(ExifParserLog) << "Failed to parse EXIF data";
        return QDateTime();
    }

    const QString dateTimeDigitized = ExifUtility::readString(data, EXIF_TAG_DATE_TIME_DIGITIZED, EXIF_IFD_EXIF);
    exif_data_unref(data);

    if (dateTimeDigitized.isEmpty()) {
        qCWarning(ExifParserLog) << "DateTimeDigitized tag not found";
        return QDateTime();
    }

    return QDateTime::fromString(dateTimeDigitized, QStringLiteral("yyyy:MM:dd HH:mm:ss"));
}

QGeoCoordinate readCoordinate(const QByteArray& buffer)
{
    ExifData* const data = ExifUtility::loadFromBuffer(buffer);
    if (!data) {
        return QGeoCoordinate();
    }

    const double latitude = readGpsDegrees(data, EXIF_TAG_GPS_LATITUDE, EXIF_TAG_GPS_LATITUDE_REF, 'N', 'S');
    const double longitude = readGpsDegrees(data, EXIF_TAG_GPS_LONGITUDE, EXIF_TAG_GPS_LONGITUDE_REF, 'E', 'W');

    ExifContent* const gpsIfd = data->ifd[EXIF_IFD_GPS];
    double altitude = readGpsRational(exif_content_get_entry(gpsIfd, static_cast<ExifTag>(EXIF_TAG_GPS_ALTITUDE)), 0, exif_data_get_byte_order(data));
    const ExifEntry* const altRefEntry = exif_content_get_entry(gpsIfd, static_cast<ExifTag>(EXIF_TAG_GPS_ALTITUDE_REF));
    if (altRefEntry && altRefEntry->data && (altRefEntry->size >= 1) && (altRefEntry->data[0] == 1)) {
        altitude = -altitude;
    }
    exif_data_unref(data);

    const QGeoCoordinate coordinate(latitude, longitude, altitude);
    return coordinate.isValid() ? coordinate : QGeoCoordinate();
}

bool write(QByteArray& buffer, const GeoTagData& geotag)
{
    ExifData* data = ExifUtility::loadFromBuffer(buffer);
    if (!data) {
        data = ExifUtility::createNew();
        if (!data) {
            qCWarning(ExifParserLog) << "Failed to create EXIF data";
            return false;
        }
    }

    const ExifByteOrder order = exif_data_get_byte_order(data);

    // Helper to get existing or create new GPS entry
    auto getOrCreateEntry = [&](ExifTag tag, ExifFormat format, unsigned long components) -> ExifEntry* {
        ExifEntry* entry = exif_content_get_entry(data->ifd[EXIF_IFD_GPS], tag);
        if (!entry) {
            entry = ExifUtility::createTag(data, EXIF_IFD_GPS, tag, format, components);
        }
        return entry;
    };

    // GPS Version ID (2.3.0.0)
    ExifEntry* versionEntry = getOrCreateEntry(static_cast<ExifTag>(EXIF_TAG_GPS_VERSION_ID), EXIF_FORMAT_BYTE, 4);
    if (versionEntry && versionEntry->data) {
        versionEntry->data[0] = 2;
        versionEntry->data[1] = 3;
        versionEntry->data[2] = 0;
        versionEntry->data[3] = 0;
    }

    // Latitude
    ExifEntry* latRefEntry = getOrCreateEntry(static_cast<ExifTag>(EXIF_TAG_GPS_LATITUDE_REF), EXIF_FORMAT_ASCII, 2);
    ExifUtility::writeGpsRef(latRefEntry, geotag.coordinate.latitude() >= 0 ? 'N' : 'S');

    ExifEntry* latEntry = getOrCreateEntry(static_cast<ExifTag>(EXIF_TAG_GPS_LATITUDE), EXIF_FORMAT_RATIONAL, 3);
    ExifUtility::writeGpsCoordinate(latEntry, order, geotag.coordinate.latitude());

    // Longitude
    ExifEntry* lonRefEntry = getOrCreateEntry(static_cast<ExifTag>(EXIF_TAG_GPS_LONGITUDE_REF), EXIF_FORMAT_ASCII, 2);
    ExifUtility::writeGpsRef(lonRefEntry, geotag.coordinate.longitude() >= 0 ? 'E' : 'W');

    ExifEntry* lonEntry = getOrCreateEntry(static_cast<ExifTag>(EXIF_TAG_GPS_LONGITUDE), EXIF_FORMAT_RATIONAL, 3);
    ExifUtility::writeGpsCoordinate(lonEntry, order, geotag.coordinate.longitude());

    // Altitude, where the coordinate has one; any the image had is another position's
    if (!qIsNaN(geotag.coordinate.altitude())) {
        ExifEntry* altRefEntry = getOrCreateEntry(static_cast<ExifTag>(EXIF_TAG_GPS_ALTITUDE_REF), EXIF_FORMAT_BYTE, 1);
        ExifUtility::writeGpsAltRef(altRefEntry, geotag.coordinate.altitude() < 0 ? 1 : 0);

        ExifEntry* altEntry = getOrCreateEntry(static_cast<ExifTag>(EXIF_TAG_GPS_ALTITUDE), EXIF_FORMAT_RATIONAL, 1);
        ExifUtility::writeRational(altEntry, order, geotag.coordinate.altitude(), 100);
    } else {
        for (const int tag : {EXIF_TAG_GPS_ALTITUDE_REF, EXIF_TAG_GPS_ALTITUDE}) {
            if (ExifEntry* const stale = exif_content_get_entry(data->ifd[EXIF_IFD_GPS], static_cast<ExifTag>(tag))) {
                exif_content_remove_entry(data->ifd[EXIF_IFD_GPS], stale);
            }
        }
    }

    // Save back to buffer
    const bool success = ExifUtility::saveToBuffer(data, buffer);
    exif_data_unref(data);

    return success;
}

}  // namespace ExifParser
