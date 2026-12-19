#pragma once

#include <QtCore/QObject>
#include <QtCore/QVariantList>
#include <QtGui/QVector3D>
#include <QtPositioning/QGeoCoordinate>
#include <QtQmlIntegration/QtQmlIntegration>

class Vehicle;

class TrajectoryPoints : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("")
public:
    TrajectoryPoints(Vehicle* vehicle, QObject* parent = nullptr);

    Q_INVOKABLE QVariantList list(void) const { return _points; }

    void start(void);
    void stop(void);
    /// Replaces the points with coords, thinned as live updates are.
    ///     @return The flight distance the points cover, as live updates would have counted it
    double bulkLoad(const QList<QGeoCoordinate>& coords);

public slots:
    void clear(void);

signals:
    void pointAdded(QGeoCoordinate coordinate);
    void updateLastPoint(QGeoCoordinate coordinate);
    void pointsCleared(void);
    void pointsBulkLoaded(void);

private slots:
    void _vehicleCoordinateChanged(QGeoCoordinate coordinate);

private:
    /// Adds coordinate to the path, or moves the last point when it continues the last segment.
    ///     @return The distance moved, or 0 when it is within the tolerance and was not added
    double _addPoint(const QGeoCoordinate& coordinate, bool notify);

    Vehicle* _vehicle;
    QVariantList _points;
    QGeoCoordinate _lastPoint;
    QVector3D _lastDirection;                           ///< Unit direction of the last segment in local east/north/up coordinates

    static constexpr double _distanceTolerance = 2.0;   ///< Meters (3D)
    static constexpr double _directionTolerance = 1.5;  ///< Degrees
};
