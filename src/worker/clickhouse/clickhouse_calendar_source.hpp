#pragma once

#include <cstdint>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "clickhouse/clickhouse_client.hpp"
#include "core/market/calendar_source.hpp"

namespace worker {

// Торговый календарь версии данных из таблицы `trading_calendar` ClickHouse
// (ФТ-3, ФТ-5).
//  - читаются только версии из `snapshots_ready`, иначе SnapshotNotFound
//  (INV-5);
//  - неизменяемые данные снапшота (готовность и полный торговый календарь)
//  кэшируются в памяти по `snapshot_id` (INV-5), а диапазон `[FromYmd, ToYmd]`
//  фильтруется в памяти;
//  - даты - дни по Москве (yyyymmdd), как хранит импортёр; порядок строго по
//  дате (INV-4);
//  - дубликат даты в данных - MarketDataError, молча выбирать одну из строк
//  нельзя;
//  - календарь строит импортёр по акциям, а не по индексу IMOEX (его свечи есть
//  в версии
//    данных, но индекс торгуется не во все дни работы биржи) - адаптер ничего
//    не выводит сам.
class ClickHouseCalendarSource final : public core::CalendarSource {
public:
  explicit ClickHouseCalendarSource(std::unique_ptr<ClickHouseClient> Client);
  // Боевая сборка: libcurl-клиент по настройкам.
  explicit ClickHouseCalendarSource(const ClickHouseConfig &Config);

  // Дни с fromYmd по toYmd включительно. fromYmd > toYmd - пустой список;
  // неверная дата (не существует в григорианском календаре) -
  // std::invalid_argument.
  std::vector<core::TradingDay> tradingDays(const std::string &SnapshotId,
                                            std::int32_t FromYmd,
                                            std::int32_t ToYmd) override;

private:
  void requireReadySnapshot(const std::string &SnapshotId);
  std::shared_ptr<const std::vector<core::TradingDay>>
  loadSnapshotCalendar(const std::string &SnapshotId);

  std::unique_ptr<ClickHouseClient> Client;
  mutable std::shared_mutex CacheMutex;
  std::unordered_set<std::string> ReadySnapshots;
  std::unordered_map<std::string,
                     std::shared_ptr<const std::vector<core::TradingDay>>>
      CalendarBySnapshot;
};

} // namespace worker
