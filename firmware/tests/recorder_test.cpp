// SPDX-License-Identifier: GPL-3.0-only
#include "host_stubs.h"

#include <csignal>
#include <sys/resource.h>

namespace host {

enum class Fault { None, Open, ShortWrite, Newline, Flush, Close, Rename, Exists };
Fault dataFault = Fault::None, metaFault = Fault::None;
FILE* metadata = nullptr;
size_t dataWrites = 0;
bool failCloseToo = false;

std::string local(const char* name) {
  CHECK(strncmp(name, "/usb0/", 6) == 0);
  return std::string(".") + name;
}

FILE* openMetadata(const char* path, const char* mode) {
  if (metaFault == Fault::Open) {
    errno = ENOSPC;
    return nullptr;
  }
  metadata = fopen(local(path).c_str(), mode);
  return metadata;
}

size_t write(const void* data, size_t size, size_t count, FILE* file) {
  if (file != metadata) ++dataWrites;
  if ((file == metadata ? metaFault : dataFault) == Fault::ShortWrite) {
    const size_t result = fwrite(data, size, count - 1, file);
    errno = ENOSPC;
    return result;
  }
  return fwrite(data, size, count, file);
}

int newline(int ch, FILE* file) {
  if (metaFault == Fault::Newline) {
    errno = ENOSPC;
    return EOF;
  }
  return fputc(ch, file);
}

int flush(FILE* file) {
  if ((file == metadata ? metaFault : dataFault) == Fault::Flush) {
    errno = ENOSPC;
    return EOF;
  }
  return fflush(file);
}

int close(FILE* file) {
  const bool fail = (file == metadata ? metaFault : dataFault) == Fault::Close || failCloseToo;
  if (file == metadata) metadata = nullptr;
  const int result = fclose(file);
  if (!fail) return result;
  errno = EIO;
  return EOF;
}

int publish(const char* from, const char* to) {
  if (metaFault == Fault::Rename
      || (metaFault == Fault::Exists && access(local(to).c_str(), F_OK) == 0)) {
    errno = metaFault == Fault::Exists ? EEXIST : EIO;
    return -1;
  }
  return rename(local(from).c_str(), local(to).c_str());
}

}  // namespace host

// Redirect the recorder's USB filesystem to the runner's private directory.
#define stat(path, info) stat(host::local(path).c_str(), info)
#define open(path, flags, mode) open(host::local(path).c_str(), flags, mode)
#define fopen host::openMetadata
#define fwrite host::write
#define fputc host::newline
#define fflush host::flush
#define fclose host::close
#define rename host::publish
#define unlink(path) unlink(host::local(path).c_str())
#define mkdir(path, mode) mkdir(host::local(path).c_str(), mode)
#define opendir(path) opendir(host::local(path).c_str())
#include "../src/recorder.cpp"
#undef stat
#undef open
#undef fopen
#undef fwrite
#undef fputc
#undef fflush
#undef fclose
#undef rename
#undef unlink
#undef mkdir
#undef opendir

namespace {

using host::Fault;

void runCapture() {
  try { captureTask(nullptr); } catch (Blocked&) {}
}

void runWriter() {
  inWriter = true;
  try { writerTask(nullptr); } catch (Blocked&) {}
  inWriter = false;
}

void edges(size_t count) {
  CHECK(edgeHandler != nullptr);
  for (size_t i = 0; i < count; ++i) {
    nowUs += 100;
    edgeHandler();
  }
}

String startClient(RecordingConfig config = {}) {
  ClientRecordingStart start;
  String error;
  CHECK(recorder.startClient("demo", {}, config, 0, start, error));
  CHECK(error.empty() && start.headerBase64.size() == 56);
  return start.sessionId;
}

void checkRestartBlocked() {
  String error;
  ClientRecordingStart other;
  CHECK(!recorder.startClient("other", {}, {}, 0, other, error));
  CHECK(usbMounted && !recorder.start("other", {}, {}, 0, error));
}

ClientRecordingChunk read(const String& id, uint64_t ack, size_t count = 512) {
  ClientRecordingChunk chunk;
  String error;
  CHECK(recorder.readClient(id, ack, count, chunk, error));
  return chunk;
}

void testRing() {
  RecordingConfig config;
  config.maxEdges = 513;
  const String id = startClient(config);
  CHECK(ringCapacity == 262144);
  ringHead = ringTail = ringCapacity - 3;
  edges(514);
  runCapture();
  CHECK(ringHead == 510 && ringUsedRecords() == 513);
  String error;
  CHECK(recorder.serviceAutomaticStop(error) && error.empty());
  CHECK(recorder.snapshot().stopReason == "max_edges");

  ClientRecordingChunk rejected;
  for (size_t limit : {0, 513}) {
    CHECK(!recorder.readClient(id, 0, limit, rejected, error));
  }
  const auto block = read(id, 0);
  CHECK(block.recordCount == 512 && block.sequenceEnd == 512);
  CHECK(block.offsetBytes == 40 && block.nextOffsetBytes == 8232);
  CHECK(block.dataBase64.size() == 10924);
  const auto retry = read(id, 0);
  CHECK(block.dataBase64 == retry.dataBase64 && block.dataCrc32 == retry.dataCrc32);
  CHECK(!recorder.readClient(id, 1, 512, rejected, error));
  CHECK(ringUsedRecords() == 513);
  checkRestartBlocked();
  const auto tail = read(id, 512, 1);
  CHECK(tail.recordCount == 1 && tail.sequenceEnd == 513 && tail.nextOffsetBytes == 8248);
  CHECK(!tail.endOfStream && !recorder.snapshot().clientCompleteWithoutKnownDrops());
  const auto end = read(id, 513, 1);
  CHECK(end.recordCount == 0 && end.endOfStream && ringUsedRecords() == 0);
  CHECK(recorder.snapshot().writtenEdges == 513 && recorder.snapshot().clientCompleteWithoutKnownDrops());
  puts("PASS ring wrap, chunk bounds, retry, invalid ACK, tail protection and EOS");
}

void testDrain(size_t count) {
  const String id = startClient();
  edges(count);
  nowUs += 7000;
  const uint64_t duration = recorder.snapshot().elapsedMs;
  onWait = nullptr;
  String error;
  for (int attempt = 0; attempt < 3; ++attempt) {
    CHECK(!recorder.stopClient(id, error) && !error.empty());
    CHECK(edgeHandler == nullptr);
    CHECK(edgeQueue->values.size() == min(count + 1, EDGE_QUEUE_LENGTH));
    const auto state = recorder.snapshot();
    CHECK(state.recording && state.stopPending && state.lastError == error);
    CHECK(!state.clientEndOfStream && !state.clientCompleteWithoutKnownDrops());
    CHECK(state.elapsedMs == duration && state.droppedIsrEdges == 0);
    const auto empty = read(id, 0);
    CHECK(empty.active && !empty.endOfStream && empty.recordCount == 0);
    checkRestartBlocked();
  }

  // For the full FIFO there was no space for a marker. Otherwise the
  // original ACK arrives before the caller retries and must be consumed.
  runCapture();
  CHECK(captureDrainSemaphore->ready == (count < EDGE_QUEUE_LENGTH));
  CHECK(recorder.snapshot().stopPending);
  onWait = runCapture;
  CHECK(!recorder.stopClient("wrong", error));
  CHECK(recorder.stopClient(id, error) && error.empty());
  CHECK(recorder.stopClient(id, error) && error.empty());
  CHECK(edgeQueue->values.empty() && !captureDrainSemaphore->ready);
  const auto stopped = recorder.snapshot();
  CHECK(!stopped.recording && !stopped.stopPending && stopped.lastError.empty());
  CHECK(stopped.capturedEdges == count && stopped.elapsedMs == duration);
  CHECK(!stopped.clientEndOfStream && stopped.clientBufferedRecords == count);
  uint64_t ack = 0;
  while (ack < count) {
    const auto chunk = read(id, ack);
    CHECK(chunk.recordCount > 0 && chunk.sequenceStart == ack && !chunk.endOfStream);
    ack = chunk.sequenceEnd;
  }
  CHECK(ack == count && read(id, ack).endOfStream);
  CHECK(recorder.snapshot().clientCompleteWithoutKnownDrops());
  printf("PASS repeated drain timeout and retry with %zu queued edges\n", count);
}

void testClock() {
  for (uint64_t start : {1000U, 0xfffffff0U}) {
    for (uint32_t ms : {15, 16, 32, 99, 100}) {
      nowUs = start * 1000;
      RecordingConfig config;
      config.maxDurationMs = 100;
      const String id = startClient(config);
      nowUs += ms * 1000;
      CHECK(recorder.snapshot().elapsedMs == ms);
      String error;
      const bool automatic = recorder.serviceAutomaticStop(error);
      CHECK(automatic == (ms == 100) && error.empty());
      if (!automatic) CHECK(recorder.stopClient(id, error));
      nowUs += 500000;
      CHECK(recorder.snapshot().elapsedMs == ms);
      CHECK(recorder.snapshot().stopReason == (automatic ? "max_duration" : "manual"));
    }
  }
  const String id = startClient();
  nowUs += (1ULL << 32) * 1000 + 32000;
  String error;
  CHECK(!recorder.serviceAutomaticStop(error));
  CHECK(recorder.stopClient(id, error));
  CHECK(recorder.snapshot().elapsedMs == (1ULL << 32) + 32);
  puts("PASS 15/16/32/99/100 ms across wrap and unlimited recording beyond 2^32 ms");
}

void testAutomaticDrain() {
  RecordingConfig config;
  config.maxDurationMs = 10;
  const String id = startClient(config);
  edges(1);
  nowUs += 9900;
  onWait = nullptr;
  String error;
  CHECK(recorder.serviceAutomaticStop(error) && !error.empty());
  CHECK(!recorder.serviceAutomaticStop(error));  // No duplicate event or second marker.
  reportMountError("unrelated mount error", 1);
  CHECK(recorder.snapshot().lastError == error && recorder.snapshot().stopPending);
  CHECK(!recorder.snapshot().clientCompleteWithoutKnownDrops());
  runCapture();
  CHECK(read(id, 0).recordCount == 1);
  CHECK(!read(id, 1).endOfStream);  // Even after the tail has been ACKed.
  CHECK(recorder.stopClient(id, error) && error.empty());
  CHECK(recorder.snapshot().stopReason == "max_duration");
  CHECK(recorder.snapshot().elapsedMs == 10 && read(id, 1).endOfStream);
  onWait = runCapture;
  puts("PASS automatic stop timeout, early tail ACK and original stop reason");
}

constexpr char segment[] = "./usb0/lightstick/disk_000.lsr";
constexpr char metadataPath[] = "./usb0/lightstick/disk.json";

void resetDisk() {
  CHECK(currentFile == nullptr && host::metadata == nullptr);
  unlink(segment);
  unlink(metadataPath);
  unlink("./usb0/lightstick/disk_001.lsr");
  CHECK(access("./usb0/lightstick/disk.json.tmp", F_OK) != 0);
  host::dataFault = host::metaFault = Fault::None;
  host::failCloseToo = false;
  host::dataWrites = 0;
  nowUs = 0xfffffff0ULL * 1000;
}

String metadataText() {
  FILE* file = fopen(metadataPath, "r");
  CHECK(file != nullptr);
  char line[128] = {};
  CHECK(fgets(line, sizeof(line), file));
  CHECK(fclose(file) == 0);
  return line;
}

void startUsb() {
  resetDisk();
  String error;
  CHECK(recorder.start("disk", {}, {}, 0, error));
  CHECK(metadataText() == "{\"state\":\"recording\",\"duration_ms\":0}\n");
  edges(2);
  runCapture();
  nowUs += 31800;
  CHECK(recorder.snapshot().elapsedMs == 32);
}

void testUsbSuccess() {
  startUsb();
  runWriter();
  host::metaFault = Fault::Exists;  // FatFs replace fallback
  String error;
  CHECK(recorder.stop(error) && error.empty());
  CHECK(metadataText() == "{\"state\":\"complete\",\"duration_ms\":32}\n");
  struct stat st{};
  CHECK(stat(segment, &st) == 0 && st.st_size == 40 + 2 * 16);
  CHECK(recorder.snapshot().writtenEdges == 2 && recorder.snapshot().lastError.empty());
  puts("PASS USB bytes, duration, successful metadata publication");
}

void checkFailure(const String& error) {
  const auto state = recorder.snapshot();
  CHECK(!error.empty() && state.lastError == error);
  CHECK(!state.recording && state.stopReason == "storage_failure");
  CHECK(currentFile == nullptr && host::metadata == nullptr);
  CHECK(metadataText().find("complete") == String::npos);
  CHECK(access("./usb0/lightstick/disk.json.tmp", F_OK) != 0);
  String retry;
  CHECK(!recorder.stop(retry) && retry == error);
}

void testWriterFailure(Fault fault, bool rollover = false) {
  startUsb();
  if (rollover) currentSegmentBytes = SEGMENT_LIMIT_BYTES;
  host::dataFault = fault;
  host::failCloseToo = fault != Fault::Close;
  writerWaitMs = !rollover && fault == Fault::Flush ? 1000 : 0;
  runWriter();
  const auto failed = recorder.snapshot();
  CHECK(failed.elapsedMs == 32 + writerWaitMs);
  writerWaitMs = 0;
  CHECK(!failed.lastError.empty() && failed.recording);
  CHECK(failed.lastError.find(fault == Fault::ShortWrite ? "write" :
    fault == Fault::Flush ? "flush" : "close") != String::npos);
  if (fault == Fault::ShortWrite) CHECK(failed.writtenEdges == 1);
  const size_t attempts = host::dataWrites;
  CHECK(pushRing(PulseRecord{}));
  runWriter();
  CHECK(host::dataWrites == attempts && ringUsedRecords() > 0);
  CHECK(access("./usb0/lightstick/disk_001.lsr", F_OK) != 0);
  checkRestartBlocked();
  nowUs += 200000;
  String error;
  CHECK(recorder.serviceAutomaticStop(error) && error == failed.lastError);
  CHECK(recorder.snapshot().elapsedMs == failed.elapsedMs);
  CHECK(ringUsedRecords() == 0);
  checkFailure(error);
}

void testUsbFailures() {
  testWriterFailure(Fault::ShortWrite);
  testWriterFailure(Fault::Flush);
  testWriterFailure(Fault::Flush, true);
  testWriterFailure(Fault::Close, true);
  for (auto fault : {Fault::Flush, Fault::Close}) {
    startUsb();
    runWriter();
    host::dataFault = fault;
    String error;
    CHECK(!recorder.stop(error));
    checkFailure(error);
  }
  puts("PASS USB short write, periodic flush, rollover, final flush/close and first error");
}

void testMetadataFailures() {
  for (auto fault : {Fault::Open, Fault::ShortWrite, Fault::Newline,
                     Fault::Flush, Fault::Close, Fault::Rename}) {
    resetDisk();
    host::metaFault = fault;
    String error;
    CHECK(!recorder.start("disk", {}, {}, 0, error));
    CHECK(!error.empty() && !recorder.snapshot().recording);
    CHECK(access(segment, F_OK) != 0 && access(metadataPath, F_OK) != 0);
    startUsb();
    runWriter();
    host::metaFault = fault;
    CHECK(!recorder.stop(error));
    checkFailure(error);
  }
  puts("PASS initial and final metadata open, write, newline, flush, close and rename failures");
}

void testUsbDrain() {
  startUsb();
  runWriter();
  edges(1);
  onWait = nullptr;
  String error;
  CHECK(!recorder.stop(error));
  CHECK(recorder.snapshot().stopPending && currentFile != nullptr);
  checkRestartBlocked();
  CHECK(metadataText().find("complete") == String::npos);
  runCapture();
  runWriter();
  onWait = runCapture;
  CHECK(recorder.stop(error) && error.empty());
  CHECK(recorder.snapshot().writtenEdges == 3 && recorder.snapshot().elapsedMs == 32);
  CHECK(metadataText().find("complete") != String::npos);

  startUsb();
  CHECK(!recorder.stop(error));  // Writer stalled with data still in the ring.
  CHECK(recorder.snapshot().droppedPsramEdges == 2);
  checkFailure(error);
  puts("PASS USB drain retry and stalled writer");
}

void testFileLimit() {
  startUsb();
  runWriter();
  struct rlimit before{};
  CHECK(getrlimit(RLIMIT_FSIZE, &before) == 0);
  auto previous = std::signal(SIGXFSZ, SIG_IGN);
  CHECK(previous != SIG_ERR);
  auto limited = before;
  limited.rlim_cur = 48;
  CHECK(setrlimit(RLIMIT_FSIZE, &limited) == 0);
  String error;
  const bool ok = recorder.stop(error);
  CHECK(setrlimit(RLIMIT_FSIZE, &before) == 0);
  CHECK(std::signal(SIGXFSZ, previous) != SIG_ERR);
  struct stat st{};
  CHECK(!ok && stat(segment, &st) == 0 && st.st_size == 48);
  CHECK(error.find("flush") != String::npos);
  checkFailure(error);
  puts("PASS real Linux file size limit, truncated LSR1 rejected");
}

void testCloseRetry() {
  startUsb();
  currentSegmentBytes = SEGMENT_LIMIT_BYTES;
  runWriter();
  CHECK(recorder.snapshot().segmentIndex == 1);
  CHECK(xSemaphoreTake(fileMutex, 0));
  String error;
  CHECK(!recorder.stop(error) && recorder.snapshot().stopPending);
  CHECK(recorder.snapshot().writtenEdges == 2);
  CHECK(metadataText().find("complete") == String::npos);
  xSemaphoreGive(fileMutex);
  onWait = nullptr;
  CHECK(recorder.stop(error) && error.empty());  // No second capture drain.
  CHECK(edgeQueue->values.empty() && metadataText().find("complete") != String::npos);
  onWait = runCapture;
  puts("PASS rollover and close-lock retry without a duplicate drain");
}

void testDisconnect() {
  startUsb();
  onWait = nullptr;
  msc_host_event_t event{};
  event.event = msc_host_event_t::MSC_DEVICE_DISCONNECTED;
  mscEventCallback(&event, nullptr);
  try { storageTask(nullptr); } catch (Blocked&) {}
  const auto state = recorder.snapshot();
  CHECK(!state.usbMounted && currentFile == nullptr && state.stopPending);
  CHECK(state.lastError == "USB drive disconnected");
  runCapture();
  String error;
  CHECK(!recorder.stop(error) && error == state.lastError);
  checkFailure(error);
  CHECK(recorder.snapshot().droppedPsramEdges == 2);
  onWait = runCapture;
  usbMounted = true;
  puts("PASS disconnect during drain, handle closed and first failure retained");
}

}  // namespace

int main() {
  String error;
  CHECK(recorder.begin(15, error));
  usbMounted = true;
  onWait = runCapture;
  testRing();
  testDrain(1);
  testDrain(2048);
  testAutomaticDrain();
  testClock();
  testUsbSuccess();
  testUsbFailures();
  testMetadataFailures();
  testUsbDrain();
  testCloseRetry();
  testDisconnect();
  testFileLimit();
  testUsbSuccess();  // A new session clears the previous sticky error.
}
