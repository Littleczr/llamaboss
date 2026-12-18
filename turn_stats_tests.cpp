// turn_stats_tests.cpp -- standalone checks for turn_stats.h TSV read-back.
// Build: cl /std:c++17 /EHsc turn_stats_tests.cpp   (or g++ -std=c++17)

#include "turn_stats.h"
#include <cmath>
#include <cstdio>
int fails=0;
#define EQ(a,b) do{auto _a=(a);auto _b=std::string(b); if(_a!=_b){printf("FAIL %s: got [%s] want [%s]\n",#a,_a.c_str(),_b.c_str());fails++;}}while(0)
#define T(x) do{if(!(x)){printf("FAIL line %d: %s\n",__LINE__,#x);fails++;}}while(0)
static bool Near(double a,double b){return std::fabs(a-b)<0.01;}
int main(){
 // FormatCount never shows "1000.0k"
 EQ(TurnStats::FormatCount(999949),"999.9k"); EQ(TurnStats::FormatCount(999950),"1.00M");
 EQ(TurnStats::FormatCount(999999),"1.00M"); EQ(TurnStats::FormatCount(1350000),"1.35M");
 EQ(TurnStats::FormatCount(612),"612"); EQ(TurnStats::FormatCount(17214),"17.2k");
 // llama-server reply
 TurnStats a; a.firstByteMs=120; a.firstTokenMs=480; a.firstContentMs=900; a.lastTokenMs=8000; a.totalMs=8100;
 a.promptTokens=13200; a.completionTokens=512; a.hasServerTimings=true; a.serverPromptN=77; a.serverCacheN=13123;
 a.serverPredictedN=512; a.serverPromptMs=46.2; a.serverPredictedMs=7100; a.serverPredictedPerSec=72.11; a.serverPromptPerSec=1666.7;
 // remote reply with reasoning
 TurnStats b; b.firstTokenMs=2100; b.firstContentMs=5000; b.lastTokenMs=9000; b.totalMs=9100;
 b.promptTokens=14000; b.completionTokens=900; b.cachedPromptTokens=12800; b.reasoningTokens=400;
 std::string file=std::string(TurnStats::TsvHeader())+"\n"+a.TsvRow("2026-09-27 22:00:00","C:\\m\\qwen.gguf")+"\n"
   +b.TsvRow("2026-09-27 22:01:00","gpt-5.6-luna")+"\r\n\n";
 auto rows=TurnStats::ParseTsv(file,1000);
 T(rows.size()==2);
 const TurnStats& x=rows[0]; const TurnStats& y=rows[1];
 T(x.hasServerTimings && x.promptTokens==13200 && x.serverCacheN==13123 && x.serverPromptN==77);
 T(Near(x.GenerationTokensPerSec(),72.11) && Near(x.PromptTokensPerSec(),1666.70));
 T(Near(x.firstTokenMs,480) && Near(x.totalMs,8100));
 T(!y.hasServerTimings && y.cachedPromptTokens==12800 && y.reasoningTokens==400);
 T(Near(y.GenerationTokensPerSec(), b.GenerationTokensPerSec()));
 T(y.PromptTokensPerSec()<0);
 EQ(y.OneLineSummary(), b.OneLineSummary());
 EQ(x.OneLineSummary(), a.OneLineSummary());
 // cap keeps newest
 auto one=TurnStats::ParseTsv(file,1); T(one.size()==1 && one[0].promptTokens==14000);
 // wrong / empty files
 T(TurnStats::ParseTsv("garbage\n1\t2\t3\n",10).empty());
 T(TurnStats::ParseTsv("",10).empty());
 // older header with fewer columns + a repeated newer header
 std::string old="time\tmodel\tprompt_tokens\tcompletion_tokens\n2026\tm\t100\t20\n"+std::string(TurnStats::TsvHeader())+"\n"+a.TsvRow("t","m")+"\n";
 auto o=TurnStats::ParseTsv(old,10); T(o.size()==2 && o[0].promptTokens==100 && o[0].completionTokens==20 && !o[0].hasServerTimings && o[1].hasServerTimings);
 // malformed numbers -> -1, row with nothing usable dropped
 auto m=TurnStats::ParseTsv(std::string(TurnStats::TsvHeader())+"\nt\tm\tabc\n",10); T(m.empty());
 // live stats unaffected by the new field
 TurnStats c; c.completionTokens=101; c.firstTokenMs=0; c.lastTokenMs=1000; T(Near(c.GenerationTokensPerSec(),100));
 // 2026-10-11 columns: cache writes, cost, finish reason, reply shape round-trip
 TurnStats d; d.totalMs=3400; d.promptTokens=32204; d.completionTokens=568; d.cachedPromptTokens=31800;
 d.cacheWriteTokens=400; d.costUsd=0.0035; d.finishReason="stop"; d.thinkBytes=0; d.replyBytes=1890; d.toolCalls=0;
 auto dr=TurnStats::ParseTsv(std::string(TurnStats::TsvHeader())+"\n"+d.TsvRow("t","anthropic/claude-haiku-5.5")+"\n",10);
 T(dr.size()==1 && dr[0].cacheWriteTokens==400 && Near(dr[0].costUsd,0.0035) && dr[0].finishReason=="stop"
   && dr[0].thinkBytes==0 && dr[0].replyBytes==1890 && dr[0].toolCalls==0);
 T(d.OneLineSummary().find("400 cache write")!=std::string::npos);
 // unset new fields stay blank and read back as unset
 T(x.cacheWriteTokens==-1 && x.costUsd<0 && x.finishReason.empty() && x.toolCalls==-1);
 // a tab inside finish_reason cannot break the row
 TurnStats e=d; e.finishReason="a\tb"; auto er=TurnStats::ParseTsv(std::string(TurnStats::TsvHeader())+"\n"+e.TsvRow("t","m")+"\n",10);
 T(er.size()==1 && er[0].finishReason=="a b" && er[0].toolCalls==0);
 // repetition stop: no usage, no finish_reason, flag survives the round trip
 TurnStats s; s.firstTokenMs=1100; s.totalMs=42200; s.thinkBytes=17900; s.replyBytes=0; s.toolCalls=0;
 s.stoppedForRepetition=true;
 std::string srow=s.TsvRow("t","m");
 // stopped_by is followed by reasoning_sent (2026-12-07) and provider (2026-12-17), both blank here
 T(srow.size()>13 && srow.compare(srow.size()-13,13,"\trepetition\t\t")==0);
 auto sr=TurnStats::ParseTsv(std::string(TurnStats::TsvHeader())+"\n"+srow+"\n",10);
 T(sr.size()==1 && sr[0].stoppedForRepetition && sr[0].promptTokens==-1 && sr[0].finishReason.empty());
 // normal reply: stopped_by blank, reads back false; old headers without the column read false
 T(!dr[0].stoppedForRepetition && d.TsvRow("t","m").back()=='\t');
 T(!o[0].stoppedForRepetition && !o[1].stoppedForRepetition);
 // header and row stay the same width
 auto cols=[](const std::string& l){ size_t n=1; for(char ch:l) if(ch=='\t') ++n; return n; };
 T(cols(TurnStats::TsvHeader())==cols(srow) && cols(srow)==cols(d.TsvRow("t","m")));
 // reasoning_sent: second to last (provider follows), read back by name, absent in older logs
 TurnStats rs; rs.totalMs=1000; rs.promptTokens=10; rs.reasoningSent="reasoning.effort=xhigh";
 const std::string rsrow=rs.TsvRow("t","basalt-qwen4");
 T(rsrow.size()>24 && rsrow.compare(rsrow.size()-24,24,"\treasoning.effort=xhigh\t")==0);
 auto rsr=TurnStats::ParseTsv(std::string(TurnStats::TsvHeader())+"\n"+rsrow+"\n",10);
 T(rsr.size()==1 && rsr[0].reasoningSent=="reasoning.effort=xhigh");
 T(rs.OneLineSummary().find("sent reasoning.effort=xhigh")!=std::string::npos);
 T(o[0].reasoningSent.empty() && dr[0].reasoningSent.empty());
 T(cols(TurnStats::TsvHeader())==cols(rsrow));
 // provider: written last, tabs scrubbed, read back by name, absent in older logs
 TurnStats pv; pv.totalMs=1000; pv.promptTokens=10; pv.provider="Google\tAI Studio";
 const std::string pvrow=pv.TsvRow("t","google/gemini-4-neon");
 T(pvrow.size()>17 && pvrow.compare(pvrow.size()-17,17,"\tGoogle AI Studio")==0);
 auto pvr=TurnStats::ParseTsv(std::string(TurnStats::TsvHeader())+"\n"+pvrow+"\n",10);
 T(pvr.size()==1 && pvr[0].provider=="Google AI Studio");
 T(o[0].provider.empty() && rsr[0].provider.empty());
 T(cols(TurnStats::TsvHeader())==cols(pvrow));
 printf(fails?"%d failures\n":"all passed\n",fails); return fails;
}
