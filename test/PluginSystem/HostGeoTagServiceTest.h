#pragma once

#include "UnitTest.h"

class HostGeoTagServiceTest : public UnitTest
{
    Q_OBJECT

private slots:
    void _ulogCaptures_test();
    void _dataFlashCaptures_test();
    void _tlogCaptures_test();
    void _tlogCameraFeedback_test();
    void _capturesErrors_test();
    void _photoInfo_test();
    void _taggedCopyHemispheres_test_data();
    void _taggedCopyHemispheres_test();
    void _taggedCopyTime_test();
    void _taggedCopyPhotoWithoutExif_test();
    void _taggedCopyKeepsOtherSegments_test();
    void _fillBytesBeforeSegment_test();
    void _damagedPhotoAnswersFast_test_data();
    void _damagedPhotoAnswersFast_test();
    void _damagedJpegHeader_test_data();
    void _damagedJpegHeader_test();
    void _secondExifSegment_test();
    void _taggedCopyNothingToWrite_test();
    void _taggedCopyErrors_test();
    void _taggedCopyExifErrors_test();
    void _cancelPhotoInfo_test();
    void _cancelTaggedCopies_test();
    void _destroyWhileRunning_test();
    void _mainThreadStaysFree_test();
};
