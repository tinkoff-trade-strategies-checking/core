#include "clickhouse/clickhouse_calendar_source.hpp"

#include <algorithm>
#include <charconv>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace worker {

namespace {

// UUID в каноническом виде 8-4-4-4-12: иное сервер отвергнет ошибкой, а нужен
// SnapshotNotFound.
bool looksLikeUuid(const std::string &S) {
  if (S.size() != 36)
    return false;
  for (std::size_t I = 0; I < S.size(); ++I) {
    const char C = S[I];
    if (I == 8 || I == 13 || I == 18 || I == 23) {
      if (C != '-')
        return false;
    } else if (!((C >= '0' && C <= '9') || (C >= 'a' && C <= 'f') ||
                 (C >= 'A' && C <= 'F'))) {
      return false;
    }
  }
  return true;
}

bool isLeap(int Y) { return (Y % 4 == 0 && Y % 100 != 0) || Y % 400 == 0; }

bool isValidYmd(std::int32_t Ymd) {
  const int Y = Ymd / 10000;
  const int M = Ymd / 100 % 100;
  const int D = Ymd % 100;
  if (Y < 1 || Y > 9999 || M < 1 || M > 12 || D < 1)
    return false;
  static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30,
                                    31, 31, 30, 31, 30, 31};
  return D <= kDays[M - 1] + (M == 2 && isLeap(Y) ? 1 : 0);
}

void validateYmd(std::int32_t Ymd) {
  if (!isValidYmd(Ymd))
    throw std::invalid_argument("неверная дата календаря: " +
                                std::to_string(Ymd));
}

// 'YYYY-MM-DD' -> yyyymmdd; иное - ошибка данных.
std::int32_t parseDate(const std::string &Text) {
  const auto Bad = [&Text] {
    return core::MarketDataError("ClickHouse: неверная дата календаря: " +
                                 Text);
  };
  if (Text.size() != 10 || Text[4] != '-' || Text[7] != '-')
    throw Bad();
  std::int32_t Digits[3] = {0, 0, 0};
  const std::size_t Starts[3] = {0, 5, 8};
  const std::size_t Lens[3] = {4, 2, 2};
  for (int I = 0; I < 3; ++I) {
    const char *First = Text.data() + Starts[I];
    const auto [ptr, ec] = std::from_chars(First, First + Lens[I], Digits[I]);
    if (ec != std::errc() || ptr != First + Lens[I])
      throw Bad();
  }
  const std::int32_t Ymd = Digits[0] * 10000 + Digits[1] * 100 + Digits[2];
  if (!isValidYmd(Ymd))
    throw Bad();
  return Ymd;
}

} // namespace

ClickHouseCalendarSource::ClickHouseCalendarSource(
    std::unique_ptr<ClickHouseClient> HttpClient)
    : Client(std::move(HttpClient)) {
  if (!Client)
    throw std::invalid_argument("ClickHouseCalendarSource: клиент не задан");
}

ClickHouseCalendarSource::ClickHouseCalendarSource(
    const ClickHouseConfig &Config)
    : ClickHouseCalendarSource(std::make_unique<CurlClickHouseClient>(Config)) {
}

void ClickHouseCalendarSource::requireReadySnapshot(
    const std::string &SnapshotId) {
  if (!looksLikeUuid(SnapshotId))
    throw core::SnapshotNotFound("версия данных не найдена: " + SnapshotId);
  {
    std::shared_lock<std::shared_mutex> Lock(CacheMutex);
    if (ReadySnapshots.contains(SnapshotId))
      return;
  }
  const auto Ready = parseTabSeparated(
      Client->query("SELECT count() FROM snapshots_ready WHERE snapshot_id = "
                    "{sid:UUID} FORMAT TabSeparated",
                    {{"sid", SnapshotId}}));
  if (Ready.size() != 1 || Ready[0].size() != 1) {
    throw core::MarketDataError(
        "ClickHouse: неожиданный ответ snapshots_ready");
  }
  if (Ready[0][0] == "0")
    throw core::SnapshotNotFound("версия данных не найдена или не готова: " +
                                 SnapshotId);
  if (Ready[0][0] != "1")
    throw core::MarketDataError(
        "ClickHouse: неожиданный ответ snapshots_ready");
  std::unique_lock<std::shared_mutex> Lock(CacheMutex);
  ReadySnapshots.insert(SnapshotId);
}

std::shared_ptr<const std::vector<core::TradingDay>>
ClickHouseCalendarSource::loadSnapshotCalendar(const std::string &SnapshotId) {
  {
    std::shared_lock<std::shared_mutex> Lock(CacheMutex);
    const auto It = CalendarBySnapshot.find(SnapshotId);
    if (It != CalendarBySnapshot.end())
      return It->second;
  }
  const auto Rows = parseTabSeparated(
      Client->query("SELECT toString(date), is_trading FROM trading_calendar "
                    "WHERE snapshot_id = {sid:UUID} "
                    "ORDER BY date ASC FORMAT TabSeparated",
                    {{"sid", SnapshotId}}));

  auto Days = std::make_shared<std::vector<core::TradingDay>>();
  Days->reserve(Rows.size());
  for (const auto &Row : Rows) {
    if (Row.size() != 2)
      throw core::MarketDataError(
          "ClickHouse: неожиданное число столбцов календаря");
    core::TradingDay Day;
    Day.Yyyymmdd = parseDate(Row[0]);
    if (Row[1] != "0" && Row[1] != "1") {
      throw core::MarketDataError(
          "ClickHouse: неверный is_trading в календаре: " + Row[1]);
    }
    Day.IsTrading = Row[1] == "1";
    if (!Days->empty() && Day.Yyyymmdd <= Days->back().Yyyymmdd) {
      throw core::MarketDataError(
          "ClickHouse: даты календаря не упорядочены (дубликат в данных?)");
    }
    Days->push_back(Day);
  }
  std::unique_lock<std::shared_mutex> Lock(CacheMutex);
  const auto [It, Inserted] =
      CalendarBySnapshot.emplace(SnapshotId, std::move(Days));
  return It->second;
}

std::vector<core::TradingDay> ClickHouseCalendarSource::tradingDays(
    const std::string &SnapshotId, std::int32_t FromYmd, std::int32_t ToYmd) {
  validateYmd(FromYmd);
  validateYmd(ToYmd);
  requireReadySnapshot(SnapshotId);

  if (FromYmd > ToYmd)
    return {};

  const auto AllDays = loadSnapshotCalendar(SnapshotId);
  const auto Begin =
      std::lower_bound(AllDays->begin(), AllDays->end(), FromYmd,
                       [](const core::TradingDay &Day, std::int32_t Ymd) {
                         return Day.Yyyymmdd < Ymd;
                       });
  const auto End =
      std::upper_bound(Begin, AllDays->end(), ToYmd,
                       [](std::int32_t Ymd, const core::TradingDay &Day) {
                         return Ymd < Day.Yyyymmdd;
                       });
  return std::vector<core::TradingDay>(Begin, End);
}

} // namespace worker
