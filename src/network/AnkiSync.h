#pragma once

#include <cstdint>

#include "network/StatsUploadClient.h"

// Exchanges the Anki review queue with anki-bridge, which sits behind the same
// sync-server URL and credentials as KOReader/CrossPoint sync (routes under
// /anki). Runs at the end of "Sync Books", "Sync Folder" and "Sync Clippings":
//   1. upload grades.log (PUT /anki/grades), then delete it
//   2. wait for the bridge to build the next queue (GET /anki/ready)
//   3. download queue.jsonl and any card images not already on the card
//   4. swap the new queue in, reset progress, delete images no longer used
// A server without the bridge answers 404, reported as Unsupported (not a failure).
namespace AnkiSync {

struct Result {
  StatsUploadClient::Result status = StatsUploadClient::Result::Skipped;
  uint16_t gradesSent = 0;
  uint16_t cards = 0;
  uint16_t imagesFetched = 0;
};

Result run();

}  // namespace AnkiSync
