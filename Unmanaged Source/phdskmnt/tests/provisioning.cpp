// Check the wire bytes produced by the miniport using the WDK layouts.
#include <phdskmnt.h>
#include <legacycompat.h>
#include <stdlib.h>
#include <string.h>

static void Check(bool ok, const char* expression, int line)
{
    if (!ok)
    {
        printf("provisioning.cpp:%d failed: %s\n", line, expression);
        exit(1);
    }
}

#define CHECK(expr) Check(!!(expr), #expr, __LINE__)

// The only other VPD branch dependency is the invalid-page error path.
#define ScsiSetCheckCondition(...) CHECK(false)
#include "provisioning-under-test.inc"

static void CheckProvisioning(bool unmap, UCHAR blockPower, UCHAR provisioningType)
{
    HW_HBA_EXT adapter = {};
    HW_LU_EXTENSION lu = {};
    lu.SupportsUnmap = unmap;
    lu.BlockPower = blockPower;
    lu.DiskSize.QuadPart = 64LL << 20;
    lu.ProvisioningType = provisioningType;

    SCSI_REQUEST_BLOCK srb = {};
    alignas(8) UCHAR data[33];
    srb.DataBuffer = data;
    srb.CdbLength = 6;
    srb.Cdb[0] = SCSIOP_INQUIRY;
    srb.Cdb[1] = 1; // EVPD
    srb.Cdb[2] = 0xB2;
    srb.Cdb[4] = 8;
    srb.DataTransferLength = 8;
    RtlFillMemory(data, sizeof(data), 0xAA);
    ScsiOpVPDDiskUnit(&adapter, &lu, &srb);
    CHECK(srb.SrbStatus == SRB_STATUS_SUCCESS && srb.ScsiStatus == SCSISTAT_GOOD);
    CHECK(srb.DataTransferLength == 8 && data[8] == 0xAA);
    CHECK(data[1] == 0xB2 && data[3] == 4);
    CHECK((data[5] & 0x80) == (unmap ? 0x80 : 0)); // LBPU
    CHECK((data[6] & 7) == provisioningType);
    const UCHAR lbprz = (data[5] >> 2) & 7;
    CHECK(lbprz == 0);

    // A 64 MiB disk has 131072 or 16384 blocks. Both commands return the last LBA.
    const UCHAR geometry512[] = { 0, 1, 0xFF, 0xFF, 0, 0, 2, 0 };
    const UCHAR geometry4k[] = { 0, 0, 0x3F, 0xFF, 0, 0, 16, 0 };
    const UCHAR* geometry = blockPower == 9 ? geometry512 : geometry4k;

    srb.CdbLength = 10;
    RtlZeroMemory(srb.Cdb, sizeof(srb.Cdb));
    srb.Cdb[0] = SCSIOP_READ_CAPACITY;
    srb.DataTransferLength = 8;
    srb.SrbStatus = SRB_STATUS_PENDING;
    RtlFillMemory(data, sizeof(data), 0xAA);
    ScsiOpReadCapacity(&adapter, &lu, &srb);
    CHECK(srb.SrbStatus == SRB_STATUS_SUCCESS && srb.ScsiStatus == SCSISTAT_GOOD);
    CHECK(srb.DataTransferLength == 8 && data[8] == 0xAA);
    CHECK(memcmp(data, geometry, 8) == 0);

    srb.CdbLength = 16;
    RtlZeroMemory(srb.Cdb, sizeof(srb.Cdb));
    srb.Cdb[0] = SCSIOP_READ_CAPACITY16;
    srb.Cdb[1] = 0x10;
    const UCHAR lengths[] = { 12, 15, 16, 32 };
    for (UCHAR length : lengths)
    {
        srb.Cdb[13] = length;
        srb.DataTransferLength = length;
        srb.SrbStatus = SRB_STATUS_PENDING;
        RtlFillMemory(data, sizeof(data), 0xAA);
        ScsiOpReadCapacity(&adapter, &lu, &srb);
        CHECK(srb.SrbStatus == SRB_STATUS_SUCCESS && srb.ScsiStatus == SCSISTAT_GOOD);
        CHECK(srb.DataTransferLength == length && data[length] == 0xAA);
        CHECK(data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 0);
        CHECK(memcmp(data + 4, geometry, 8) == 0);
        if (length >= 16)
        {
            CHECK((data[14] & 0x80) == (unmap ? 0x80 : 0)); // LBPME
            CHECK(((data[14] >> 6) & 1) == lbprz);
        }
    }
}

int main()
{
    CheckProvisioning(true, 9, PROVISIONING_TYPE_THIN);
    CheckProvisioning(true, 12, PROVISIONING_TYPE_THIN);
    CheckProvisioning(true, 9, 0);
    CheckProvisioning(false, 9, 0);
    CheckProvisioning(false, 12, PROVISIONING_TYPE_THIN);
    puts("PASS: provisioning VPD and READ CAPACITY(16) agree");
    return 0;
}
