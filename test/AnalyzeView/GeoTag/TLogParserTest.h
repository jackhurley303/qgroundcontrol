#pragma once

#include "UnitTest.h"

class TLogParserTest : public UnitTest
{
    Q_OBJECT

private slots:
    void _imageCapturedTest();
    void _cameraFeedbackTest();
    void _bothMessagesTest();
    void _repeatedIndexTest();
    void _reusedIndexTest();
    void _failedCaptureTest();
    void _unknownUtcTimeTest();
    void _recordTimeOutOfRangeTest();
    void _captureOrderTest();
    void _noCaptureTest();
    void _truncatedLogTest();
    void _damagedLogTest();
    void _controllerTagsImagesTest();
};
