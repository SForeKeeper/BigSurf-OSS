// SPDX-License-Identifier: BSD-3-Clause
// HostTransport's device boundary for the differential association trace.
// The kext selects payload layouts from the image's command-version TLV.
struct OSData {
    std::vector<uint8_t> bytes;
    const void *getBytesNoCopy() const {return bytes.data();}
    size_t getLength() const {return bytes.size();}
} image;
CommandVersions imageVersions;
struct {unsigned txQueueReleasedLive=0;} dmaAudit;
void *deviceMapper() {return nullptr;}
OSData *getProperty(const char *) {return &image;}
bool hardwareAddress(uint8_t *address) {
    const uint8_t own[]={2,3,4,5,6,7};std::memcpy(address,own,6);return true;
}
bool armNotification(CommandId) {return true;}
Error waitNotification(void *,size_t &,unsigned) {return Error::None;}
std::function<bool(unsigned,unsigned)> kickTx;
void recordCommand(CommandId id,Bytes payload,uint8_t fallback) const {
    const auto version=imageVersions.command(id,fallback);
    std::printf("%02x:%02x v%u ",id.group,id.opcode,version);
    for(size_t i=0;i<payload.size;++i)std::printf("%02x",payload.data[i]);
    std::putchar('\n');
}
