#include "migratecommon.h"
#include "poolcommon/path.h"
#include "poolcore/coinLibrary.h"
#include "poolcore/plugin.h"
#include "asyncio/asyncio.h"
#include "asyncio/coroutine.h"
#include "asyncio/http.h"
#include "asyncio/socket.h"
#include "asyncio/socketSSL.h"
#include "p2putils/xmstream.h"
#include "rapidjson/document.h"
#include "loguru.hpp"

#include <rocksdb/db.h>
#include <rocksdb/write_batch.h>

#include <algorithm>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <limits>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef WIN32
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#endif

extern CPluginContext gPluginContext;

static constexpr const char *CoinGeckoHost = "pro-api.coingecko.com";
// Free source of daily prices, uses CoinGecko coin identifiers
static constexpr const char *DefiLlamaHost = "coins.llama.fi";

static constexpr uint64_t ConnectTimeoutUs = 15 * 1000000;
static constexpr uint64_t RequestTimeoutUs = 30 * 1000000;
static constexpr uint64_t RateLimitSleepUs = 65 * 1000000;
static constexpr uint64_t InterRequestSleepUs = 500000;
static constexpr uint64_t ErrorRetrySleepUs = 30 * 1000000;
static constexpr unsigned MaxRetries = 3;
static constexpr unsigned MaxRateLimits = 10;
static constexpr int64_t SecondsPerDay = 24 * 3600;
// Up to 90 days per request CoinGecko returns hourly prices
static constexpr int64_t HourlyChunkDuration = 90 * SecondsPerDay;
static constexpr int64_t DailyChunkDuration = 365 * SecondsPerDay;
// Hourly prices are requested for the last 2 years, daily prices for everything older.
// CoinGecko Basic plan has no access beyond the same 2 years, older prices are taken from DefiLlama.
static constexpr int64_t HourlyHistoryDuration = 729 * SecondsPerDay;
// CoinGecko error code: requested time range is not available on the current plan
static constexpr int HistoryRangeErrorCode = 10012;
// Payouts older than the first known price by more than this value stay without exchange rate
static constexpr int64_t MaxDistanceToFirstPrice = 2 * SecondsPerDay;

struct CPriceHistoryContext {
  asyncBase *Base;
  HostAddress CoinGeckoAddress;
  HostAddress DefiLlamaAddress;
  aioUserEvent *SleepEvent;
  rocksdb::DB *Db;
  std::vector<std::string> CoinIds;
  std::unordered_map<std::string, int64_t> CoinStartTimestamp; // coinGeckoId → earliest payout
  std::string ApiKey;
  bool FullHistoryAvailable = false; // CoinGecko Analyst plan and above
  bool Success = false;
};

static int64_t partitionToTimestamp(const std::string &partName)
{
  int year = 0, month = 0;
  if (sscanf(partName.c_str(), "%d.%d", &year, &month) != 2)
    return 0;
  struct tm tm = {};
  tm.tm_year = year - 1900;
  tm.tm_mon = month - 1;
  tm.tm_mday = 1;
  return timegm(&tm);
}

static std::string formatDate(int64_t timestamp)
{
  time_t t = static_cast<time_t>(timestamp);
  struct tm tm;
  gmtime_r(&t, &tm);
  return std::format("{:04d}-{:02d}-{:02d}", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

static int64_t findEarliestPayoutTimestamp(const std::filesystem::path &coinPath)
{
  std::string earliestPartition;
  for (const char *dbName : {"payouts", "pplns.payouts"}) {
    std::filesystem::path dbPath = coinPath / dbName;
    if (!std::filesystem::is_directory(dbPath))
      continue;

    for (std::filesystem::directory_iterator PI(dbPath), PIE; PI != PIE; ++PI) {
      if (!is_directory(PI->status()))
        continue;
      std::string partName = PI->path().filename().generic_string();
      if (earliestPartition.empty() || partName < earliestPartition)
        earliestPartition = partName;
    }
  }

  return earliestPartition.empty() ? 0 : partitionToTimestamp(earliestPartition);
}

static std::vector<std::string> discoverCoins(const std::filesystem::path &sourceDatabase,
                                               std::unordered_map<std::string, int64_t> &startTimestamps)
{
  std::set<std::string> seen;
  std::vector<std::string> result;

  for (std::filesystem::directory_iterator I(sourceDatabase), IE; I != IE; ++I) {
    if (!is_directory(I->status()))
      continue;

    std::string name = I->path().filename().generic_string();
    if (name.starts_with("__"))
      continue;
    if (isNonCoinDirectory(name))
      continue;

    CCoinInfo info = CCoinLibrary::get(name.c_str());
    if (info.Name.empty()) {
      for (const auto &proc : gPluginContext.AddExtraCoinProcs) {
        if (proc(name.c_str(), info))
          break;
      }
    }

    if (info.Name.empty()) {
      CLOG_F(WARNING, "Unknown directory in database path: {}", name);
      continue;
    }

    if (info.IsAlgorithm)
      continue;

    if (info.CoinGeckoName.empty()) {
      CLOG_F(WARNING, "{}: no CoinGecko mapping, skipping", info.Name);
      continue;
    }

    int64_t earliest = findEarliestPayoutTimestamp(I->path());
    if (earliest == 0)
      continue;

    auto &ts = startTimestamps[info.CoinGeckoName];
    if (ts == 0 || earliest < ts)
      ts = earliest;

    if (seen.insert(info.CoinGeckoName).second) {
      CLOG_F(INFO, "Found coin: {} (CoinGecko: {}, earliest: {})", info.Name, info.CoinGeckoName, formatDate(earliest));
      result.push_back(info.CoinGeckoName);
    }
  }

  // Exchange rates are stored as coin/BTC and BTC/USD, so bitcoin prices are required for any coin
  if (!result.empty()) {
    int64_t earliest = std::numeric_limits<int64_t>::max();
    for (const auto &[coinId, timestamp] : startTimestamps)
      earliest = std::min(earliest, timestamp);
    startTimestamps["bitcoin"] = earliest;
    if (seen.insert("bitcoin").second)
      result.push_back("bitcoin");
  }

  return result;
}

static std::string makeKey(const std::string &coinId, uint64_t timestamp)
{
  std::string key;
  key.reserve(coinId.size() + 1 + 8);
  key.append(coinId);
  key.push_back('\0');
  uint8_t buf[8];
  for (int i = 7; i >= 0; i--) {
    buf[i] = static_cast<uint8_t>(timestamp & 0xFF);
    timestamp >>= 8;
  }
  key.append(reinterpret_cast<const char *>(buf), 8);
  return key;
}

static int64_t getFirstStoredTimestamp(rocksdb::DB *db, const std::string &coinId)
{
  std::string prefix = coinId;
  prefix.push_back('\0');

  std::unique_ptr<rocksdb::Iterator> it(db->NewIterator(rocksdb::ReadOptions()));
  it->Seek(prefix);
  if (!it->Valid() || !it->key().starts_with(prefix) || it->key().size() != prefix.size() + 8)
    return 0;

  const uint8_t *ts = reinterpret_cast<const uint8_t *>(it->key().data() + prefix.size());
  uint64_t timestamp = 0;
  for (int i = 0; i < 8; i++)
    timestamp = (timestamp << 8) | ts[i];

  return static_cast<int64_t>(timestamp);
}

static int64_t getLastStoredTimestamp(rocksdb::DB *db, const std::string &coinId)
{
  std::string seekKey;
  seekKey.append(coinId);
  seekKey.push_back('\x01');

  rocksdb::ReadOptions readOptions;
  std::unique_ptr<rocksdb::Iterator> it(db->NewIterator(readOptions));
  it->Seek(seekKey);
  if (!it->Valid())
    it->SeekToLast();
  else
    it->Prev();

  if (!it->Valid())
    return 0;

  rocksdb::Slice key = it->key();
  const char *data = key.data();
  size_t size = key.size();

  if (size != coinId.size() + 1 + 8)
    return 0;
  if (memcmp(data, coinId.data(), coinId.size()) != 0 || data[coinId.size()] != '\0')
    return 0;

  const uint8_t *ts = reinterpret_cast<const uint8_t *>(data + coinId.size() + 1);
  uint64_t timestamp = 0;
  for (int i = 0; i < 8; i++)
    timestamp = (timestamp << 8) | ts[i];

  return static_cast<int64_t>(timestamp);
}

static void buildGetQuery(const char *host, const std::string &path, xmstream &out)
{
  out.reset();
  out.write("GET ");
  out.write(path.data(), path.size());
  out.write(" HTTP/1.1\r\n");
  out.write("Host: ");
  out.write(host, strlen(host));
  out.write("\r\n");
  out.write("User-Agent: poolcore/1.0\r\n");
  out.write("Accept: application/json\r\n");
  out.write("\r\n");
}

enum class EPriceSource {
  CoinGeckoHourly,
  CoinGeckoDaily,
  DefiLlamaDaily
};

static const char *priceSourceName(EPriceSource source)
{
  switch (source) {
    case EPriceSource::CoinGeckoHourly: return "CoinGecko, hourly";
    case EPriceSource::CoinGeckoDaily: return "CoinGecko, daily";
    case EPriceSource::DefiLlamaDaily: return "DefiLlama, daily";
  }

  return "unknown";
}

enum class ERequestResult {
  Success,
  RateLimited,
  HistoryLimited,
  NotFound,
  AccessDenied,
  Error
};

// Error response formats: {"status":{"error_code":...}} and {"error":{"status":{"error_code":...}}}
static int getErrorCode(const rapidjson::Document &document)
{
  if (!document.IsObject())
    return 0;

  const rapidjson::Value *object = &document;
  auto errorIt = document.FindMember("error");
  if (errorIt != document.MemberEnd() && errorIt->value.IsObject())
    object = &errorIt->value;

  auto statusIt = object->FindMember("status");
  if (statusIt == object->MemberEnd() || !statusIt->value.IsObject())
    return 0;
  auto codeIt = statusIt->value.FindMember("error_code");
  return codeIt != statusIt->value.MemberEnd() && codeIt->value.IsInt() ? codeIt->value.GetInt() : 0;
}

static HTTPClient *createHttpsClient(asyncBase *base, const HostAddress &address)
{
  // asyncio requires the caller to provide the transport socket
  socketTy sock = socketCreate(address.family, SOCK_STREAM, IPPROTO_TCP, 1);
  if (sock < 0)
    return nullptr;
  SSLSocket *sslSocket = sslSocketNew(base, newSocketIo(base, sock), nullptr);
  return httpsClientNew(base, sslSocket);
}

static ERequestResult requestJson(
  CPriceHistoryContext *ctx,
  const char *host,
  const HostAddress &address,
  const std::string &path,
  const std::string &coinId,
  rapidjson::Document &document)
{
  xmstream query;
  buildGetQuery(host, path, query);

  HTTPClient *client = createHttpsClient(ctx->Base, address);
  if (!client) {
    CLOG_F(ERROR, "  {}: can't create socket", coinId);
    return ERequestResult::Error;
  }
  HTTPParseDefaultContext parseCtx;
  httpParseDefaultInit(&parseCtx, client);

  int connectResult = ioHttpConnect(client, &address, host, ConnectTimeoutUs);
  if (connectResult != 0) {
    CLOG_F(ERROR, "  {}: can't connect to {}", coinId, host);
    httpClientDelete(client);
    return ERequestResult::Error;
  }

  AsyncOpStatus requestStatus = ioHttpRequest(
    client,
    query.data<const char>(),
    query.sizeOf(),
    RequestTimeoutUs,
    httpParseDefault,
    &parseCtx);

  unsigned httpCode = parseCtx.resultCode;
  httpClientDelete(client);

  if (requestStatus != aosSuccess) {
    CLOG_F(ERROR, "  {}: request to {} failed, status={}", coinId, host, static_cast<unsigned>(requestStatus));
    return ERequestResult::Error;
  }

  if (httpCode == 429) {
    CLOG_F(WARNING, "  {}: rate limited by {} (429)", coinId, host);
    return ERequestResult::RateLimited;
  }

  if (httpCode == 404)
    return ERequestResult::NotFound;

  document.Parse(parseCtx.body.data, parseCtx.body.size);

  if (httpCode != 200) {
    int errorCode = document.HasParseError() ? 0 : getErrorCode(document);
    if (errorCode == HistoryRangeErrorCode)
      return ERequestResult::HistoryLimited;
    CLOG_F(ERROR, "  {}: {} returned HTTP {}, error code {}", coinId, host, httpCode, errorCode);
    return httpCode == 401 || httpCode == 403 ? ERequestResult::AccessDenied : ERequestResult::Error;
  }

  if (document.HasParseError() || !document.IsObject()) {
    CLOG_F(ERROR, "  {}: {} returned invalid JSON", coinId, host);
    return ERequestResult::Error;
  }

  return ERequestResult::Success;
}

static ERequestResult fetchCoinGecko(
  CPriceHistoryContext *ctx,
  const std::string &coinId,
  int64_t fromTimestamp,
  int64_t toTimestamp,
  bool daily,
  std::vector<std::pair<int64_t, double>> &prices)
{
  std::string path = std::format(
    "/api/v3/coins/{}/market_chart/range?vs_currency=usd&precision=full&from={}&to={}{}&x_cg_pro_api_key={}",
    coinId, fromTimestamp, toTimestamp, daily ? "&interval=daily" : "", ctx->ApiKey);

  rapidjson::Document document;
  ERequestResult result = requestJson(ctx, CoinGeckoHost, ctx->CoinGeckoAddress, path, coinId, document);
  if (result != ERequestResult::Success)
    return result;

  if (!document.HasMember("prices") || !document["prices"].IsArray()) {
    CLOG_F(ERROR, "  {}: missing 'prices' array", coinId);
    return ERequestResult::Error;
  }

  const auto &pricesArray = document["prices"].GetArray();
  prices.reserve(pricesArray.Size());
  for (const auto &entry : pricesArray) {
    if (!entry.IsArray() || entry.Size() != 2 || !entry[0].IsNumber() || !entry[1].IsNumber())
      continue;
    prices.emplace_back(static_cast<int64_t>(entry[0].GetDouble() / 1000), entry[1].GetDouble());
  }

  return ERequestResult::Success;
}

static ERequestResult fetchDefiLlama(
  CPriceHistoryContext *ctx,
  const std::string &coinId,
  int64_t fromTimestamp,
  int64_t toTimestamp,
  std::vector<std::pair<int64_t, double>> &prices)
{
  std::string assetId = "coingecko:" + coinId;
  int64_t pointsNum = (toTimestamp - fromTimestamp) / SecondsPerDay + 1;
  std::string path = std::format("/chart/{}?start={}&span={}&period=1d", assetId, fromTimestamp, pointsNum);

  rapidjson::Document document;
  ERequestResult result = requestJson(ctx, DefiLlamaHost, ctx->DefiLlamaAddress, path, coinId, document);
  if (result != ERequestResult::Success)
    return result;

  if (!document.HasMember("coins") || !document["coins"].IsObject()) {
    CLOG_F(ERROR, "  {}: missing 'coins' object", coinId);
    return ERequestResult::Error;
  }

  // Coin is absent in response if there are no prices for the requested range
  const auto &coins = document["coins"];
  auto coinIt = coins.FindMember(assetId.c_str());
  if (coinIt == coins.MemberEnd())
    return ERequestResult::Success;

  if (!coinIt->value.IsObject() || !coinIt->value.HasMember("prices") || !coinIt->value["prices"].IsArray()) {
    CLOG_F(ERROR, "  {}: missing 'prices' array", coinId);
    return ERequestResult::Error;
  }

  for (const auto &entry : coinIt->value["prices"].GetArray()) {
    if (!entry.IsObject() || !entry.HasMember("timestamp") || !entry["timestamp"].IsInt64() ||
        !entry.HasMember("price") || !entry["price"].IsNumber())
      continue;
    int64_t timestamp = entry["timestamp"].GetInt64();
    if (timestamp >= fromTimestamp && timestamp < toTimestamp)
      prices.emplace_back(timestamp, entry["price"].GetDouble());
  }

  return ERequestResult::Success;
}

static ERequestResult fetchChunkWithRetries(
  CPriceHistoryContext *ctx,
  const std::string &coinId,
  int64_t fromTimestamp,
  int64_t toTimestamp,
  EPriceSource source,
  std::vector<std::pair<int64_t, double>> &prices)
{
  unsigned rateLimitCount = 0;
  unsigned errorCount = 0;
  for (;;) {
    prices.clear();
    ERequestResult result = source == EPriceSource::DefiLlamaDaily ?
      fetchDefiLlama(ctx, coinId, fromTimestamp, toTimestamp, prices) :
      fetchCoinGecko(ctx, coinId, fromTimestamp, toTimestamp, source == EPriceSource::CoinGeckoDaily, prices);
    if (result == ERequestResult::RateLimited) {
      if (++rateLimitCount > MaxRateLimits) {
        CLOG_F(ERROR, "  {}: too many rate limits, aborting", coinId);
        return ERequestResult::Error;
      }
      CLOG_F(INFO, "  {}: sleeping 65s (rate limit)", coinId);
      ioSleep(ctx->SleepEvent, RateLimitSleepUs);
    } else if (result == ERequestResult::Error) {
      if (++errorCount >= MaxRetries)
        return ERequestResult::Error;
      CLOG_F(WARNING, "  {}: error, retrying in 30s (attempt {}/{})", coinId, errorCount, MaxRetries);
      ioSleep(ctx->SleepEvent, ErrorRetrySleepUs);
    } else {
      return result;
    }
  }
}

// Request 3-year-old prices to check API key and detect history limit of the current plan
static bool detectHistoryLimit(CPriceHistoryContext *ctx)
{
  int64_t now = static_cast<int64_t>(time(nullptr));
  int64_t probeFrom = now - 3 * 365 * SecondsPerDay;

  std::vector<std::pair<int64_t, double>> prices;
  switch (fetchChunkWithRetries(ctx, "bitcoin", probeFrom, probeFrom + SecondsPerDay, EPriceSource::CoinGeckoDaily, prices)) {
    case ERequestResult::Success:
      CLOG_F(INFO, "CoinGecko: full price history available");
      ctx->FullHistoryAvailable = true;
      return true;
    case ERequestResult::HistoryLimited:
      CLOG_F(INFO, "CoinGecko: current plan is limited to 2 years, DefiLlama daily prices will be used for older data");
      ctx->FullHistoryAvailable = false;
      return true;
    default:
      CLOG_F(ERROR, "CoinGecko: history request failed, check API key");
      return false;
  }
}

static bool writePriceBatch(
  rocksdb::DB *db,
  const std::string &coinId,
  const std::vector<std::pair<int64_t, double>> &prices)
{
  if (prices.empty())
    return true;

  rocksdb::WriteBatch batch;
  for (const auto &[timestamp, price] : prices) {
    std::string key = makeKey(coinId, static_cast<uint64_t>(timestamp));
    batch.Put(key, rocksdb::Slice(reinterpret_cast<const char *>(&price), sizeof(double)));
  }

  rocksdb::WriteOptions writeOptions;
  rocksdb::Status status = db->Write(writeOptions, &batch);
  if (!status.ok()) {
    CLOG_F(ERROR, "  {}: RocksDB write failed: {}", coinId, status.ToString());
    return false;
  }

  return true;
}

static ERequestResult downloadChunk(CPriceHistoryContext *ctx, const std::string &coinId, int64_t from, int64_t to, EPriceSource source)
{
  std::vector<std::pair<int64_t, double>> prices;
  ERequestResult result = fetchChunkWithRetries(ctx, coinId, from, to, source, prices);
  if (result == ERequestResult::NotFound)
    return result;

  if (result != ERequestResult::Success) {
    CLOG_F(ERROR, "  {}: failed for chunk {}..{} ({})", coinId, formatDate(from), formatDate(to), priceSourceName(source));
    return ERequestResult::Error;
  }

  if (!writePriceBatch(ctx->Db, coinId, prices))
    return ERequestResult::Error;

  CLOG_F(INFO, "  {}: fetched {}..{} ({} points, {})", coinId, formatDate(from), formatDate(to), prices.size(), priceSourceName(source));
  ioSleep(ctx->SleepEvent, InterRequestSleepUs);
  return ERequestResult::Success;
}

static bool downloadCoinHistory(CPriceHistoryContext *ctx, const std::string &coinId)
{
  int64_t now = static_cast<int64_t>(time(nullptr));
  int64_t hourlyStart = now - HourlyHistoryDuration;
  int64_t startTime = ctx->CoinStartTimestamp.at(coinId);

  CLOG_F(INFO, "{}: starting download", coinId);

  struct CChunk {
    int64_t From;
    int64_t To;
    EPriceSource Source;
  };

  EPriceSource dailySource = ctx->FullHistoryAvailable ? EPriceSource::CoinGeckoDaily : EPriceSource::DefiLlamaDaily;
  auto split = [hourlyStart, dailySource](int64_t from, int64_t to) {
    std::vector<CChunk> chunks;
    while (from < to) {
      bool daily = from < hourlyStart;
      int64_t chunkEnd = daily ? std::min(from + DailyChunkDuration, hourlyStart) : from + HourlyChunkDuration;
      chunkEnd = std::min(chunkEnd, to);
      chunks.push_back({from, chunkEnd, daily ? dailySource : EPriceSource::CoinGeckoHourly});
      from = chunkEnd;
    }
    return chunks;
  };

  std::vector<CChunk> chunks;
  int64_t firstStored = getFirstStoredTimestamp(ctx->Db, coinId);
  if (firstStored > 0) {
    // Older part can be missing if database was created for another set of coins or by previous version.
    // Go from new to old: stored range must stay continuous if download is interrupted
    if (startTime + SecondsPerDay < firstStored) {
      chunks = split(startTime, firstStored);
      std::reverse(chunks.begin(), chunks.end());
    }

    int64_t resumeFrom = getLastStoredTimestamp(ctx->Db, coinId) + 1;
    CLOG_F(INFO, "  {}: already have {}..{}", coinId, formatDate(firstStored), formatDate(resumeFrom));
    std::vector<CChunk> newChunks = split(resumeFrom, now);
    chunks.insert(chunks.end(), newChunks.begin(), newChunks.end());
  } else {
    chunks = split(startTime, now);
  }

  for (const CChunk &chunk : chunks) {
    ERequestResult result = downloadChunk(ctx, coinId, chunk.From, chunk.To, chunk.Source);
    if (result == ERequestResult::NotFound) {
      CLOG_F(WARNING, "  {}: coin not found ({}), skipping", coinId, priceSourceName(chunk.Source));
      return true;
    }
    if (result != ERequestResult::Success)
      return false;
  }

  CLOG_F(INFO, "{}: completed", coinId);
  return true;
}

static void priceHistoryCoroutine(void *arg)
{
  CPriceHistoryContext *ctx = static_cast<CPriceHistoryContext *>(arg);

  ctx->Success = detectHistoryLimit(ctx);
  if (ctx->Success) {
    for (const auto &coinId : ctx->CoinIds) {
      if (!downloadCoinHistory(ctx, coinId)) {
        CLOG_F(ERROR, "{}: failed, continuing with next coin", coinId);
        ctx->Success = false;
      }
    }

    if (ctx->Success)
      CLOG_F(INFO, "All coins completed successfully");
    else
      CLOG_F(ERROR, "Some coins had errors, check log above");
  }

  postQuitOperation(ctx->Base);
}

static bool resolveHost(const char *hostName, HostAddress &address)
{
  struct hostent *host = gethostbyname(hostName);
  if (!host || !host->h_addr_list[0]) {
    CLOG_F(ERROR, "Can't resolve {}", hostName);
    return false;
  }

  address.ipv4 = reinterpret_cast<struct in_addr *>(host->h_addr_list[0])->s_addr;
  address.port = 443;
  address.family = AF_INET;
  return true;
}

bool fetchPriceHistory(const char *sourceDatabase, const char *dbPath, const char *apiKey)
{
  CLOG_F(INFO, "Fetching price history to {}", dbPath);
  CLOG_F(INFO, "Discovering coins from {}", sourceDatabase);

  std::unordered_map<std::string, int64_t> coinStartTimestamps;
  std::vector<std::string> coinIds = discoverCoins(sourceDatabase, coinStartTimestamps);
  if (coinIds.empty()) {
    CLOG_F(ERROR, "No coins with payout data found in {}", sourceDatabase);
    return false;
  }

  CLOG_F(INFO, "Will fetch price history for {} coins", coinIds.size());

  rocksdb::Options options;
  options.create_if_missing = true;
  options.compression = rocksdb::kZSTD;
  rocksdb::DB *rawDb = nullptr;
  rocksdb::Status status = rocksdb::DB::Open(options, dbPath, &rawDb);
  if (!status.ok()) {
    CLOG_F(ERROR, "Can't open database {}: {}", dbPath, status.ToString());
    return false;
  }
  std::unique_ptr<rocksdb::DB> db(rawDb);

  if (initializeAsyncIo(aiNone) != 0) {
    CLOG_F(ERROR, "Can't initialize asyncio library");
    return false;
  }
  asyncBase *base = createAsyncBase(amOSDefault, 1);

  HostAddress coinGeckoAddress;
  HostAddress defiLlamaAddress;
  if (!resolveHost(CoinGeckoHost, coinGeckoAddress) || !resolveHost(DefiLlamaHost, defiLlamaAddress))
    return false;

  CPriceHistoryContext ctx;
  ctx.Base = base;
  ctx.CoinGeckoAddress = coinGeckoAddress;
  ctx.DefiLlamaAddress = defiLlamaAddress;
  ctx.Db = db.get();
  ctx.CoinIds = std::move(coinIds);
  ctx.CoinStartTimestamp = std::move(coinStartTimestamps);
  ctx.ApiKey = apiKey;
  ctx.SleepEvent = newUserEvent(base, 0, nullptr, nullptr);

  coroutineCall(coroutineNew([](void *arg) {
    priceHistoryCoroutine(arg);
  }, &ctx, 0x100000));

  asyncLoop(base);

  deleteUserEvent(ctx.SleepEvent);
  CLOG_F(INFO, "Price history fetch {}", ctx.Success ? "completed" : "failed");
  return ctx.Success;
}

double CPriceDatabase::lookupPrice(const std::string &coinGeckoId, int64_t timestamp) const
{
  auto coinIt = Prices.find(coinGeckoId);
  if (coinIt == Prices.end() || coinIt->second.empty())
    return 0.0;

  const auto &m = coinIt->second;
  auto it = m.lower_bound(timestamp);

  if (it == m.end())
    return std::prev(it)->second;
  if (it->first == timestamp)
    return it->second;
  if (it == m.begin())
    return it->first - timestamp <= MaxDistanceToFirstPrice ? it->second : 0.0;

  auto prev = std::prev(it);
  return (timestamp - prev->first <= it->first - timestamp) ? prev->second : it->second;
}

bool loadPriceDatabase(const std::filesystem::path &dbPath, CPriceDatabase &out)
{
  CLOG_F(INFO, "Loading price database from {}", dbPath);

  rocksdb::Options options;
  options.create_if_missing = false;
  rocksdb::DB *rawDb = nullptr;
  std::string dbPathStr = dbPath.generic_string();
  rocksdb::Status status = rocksdb::DB::Open(options, dbPathStr, &rawDb);
  if (!status.ok()) {
    CLOG_F(ERROR, "Can't open price database {}: {}", dbPathStr, status.ToString());
    return false;
  }
  std::unique_ptr<rocksdb::DB> db(rawDb);

  unsigned totalRecords = 0;
  rocksdb::ReadOptions readOptions;
  std::unique_ptr<rocksdb::Iterator> it(db->NewIterator(readOptions));
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    rocksdb::Slice key = it->key();
    rocksdb::Slice value = it->value();

    // Key format: coinGeckoId\0 + 8-byte big-endian timestamp
    const char *keyData = key.data();
    size_t keySize = key.size();

    // Find the \0 separator
    const char *sep = static_cast<const char *>(memchr(keyData, '\0', keySize));
    if (!sep || keyData + keySize - sep - 1 != 8)
      continue;

    std::string coinId(keyData, sep - keyData);

    const uint8_t *ts = reinterpret_cast<const uint8_t *>(sep + 1);
    int64_t timestamp = 0;
    for (int i = 0; i < 8; i++)
      timestamp = (timestamp << 8) | ts[i];

    if (value.size() != sizeof(double))
      continue;

    double price;
    memcpy(&price, value.data(), sizeof(double));

    out.Prices[coinId][timestamp] = price;
    totalRecords++;
  }

  CLOG_F(INFO, "Loaded {} price records for {} coins", totalRecords, out.Prices.size());
  return true;
}
