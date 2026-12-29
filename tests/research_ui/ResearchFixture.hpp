#pragma once
#include "widgets/ResearchProcess.hpp"

class FixtureProvider : public ResearchProcess {
public:
    struct Request { quint64 id; QString script; QStringList args; QString contact; };
    QList<Request> requests;
    int cancellations = 0;
    void run(quint64 id, const QString& script, const QStringList& args, const QString& contact = {}) override {
        requests.append({id, script, args, contact});
    }
    void cancel() override { ++cancellations; }
    void reply(int index, const QByteArray& data, const QString& error = {}, const QString& diagnostics = {}) {
        emit completed(requests.at(index).id, data, error, diagnostics);
    }
};

namespace {
constexpr auto fixtureContact = "Fixture operator edgar@fixture.test";
constexpr auto userAgentKey = "SEC_API_USER_AGENT";
constexpr auto filingPage = R"(FILINGS_DATA:{"symbol":"AAPL","items":[{"filing_date":"2026-09-30","form":"10-K","primary_document_description":"Annual report","primary_document":"annual.htm","accession_no":"0000320193-26-000001","url":"https://www.sec.gov/Archives/edgar/data/320193/000032019326000001/"}],"metadata":{"daysBack":730,"retrievedAt":"2026-10-01T03:00:00+00:00","truncated":false,"warnings":[]}})";
}
