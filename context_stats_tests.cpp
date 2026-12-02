// context_stats_tests.cpp -- standalone checks for context_stats.h: the
// "Filled by" breakdown, the ctx_calibration.tsv read-back and the
// meter's anchored estimate; plus think_blocks.h (the length-only twin
// of the wire's reasoning stripper).
// Build: cl /std:c++17 /EHsc context_stats_tests.cpp   (or g++ -std=c++17)

#include "context_stats.h"
#include "think_blocks.h"
#include <cmath>
#include <cstdio>
int fails=0;
#define EQ(a,b) do{auto _a=(a);auto _b=std::string(b); if(_a!=_b){printf("FAIL %s: got [%s] want [%s]\n",#a,_a.c_str(),_b.c_str());fails++;}}while(0)
#define T(x) do{if(!(x)){printf("FAIL line %d: %s\n",__LINE__,#x);fails++;}}while(0)
static const HudSection* Find(const HudModel& m,const char* t){for(auto& s:m.sections) if(s.title==t) return &s; return nullptr;}
static const HudRow* Row(const HudSection* s,const char* l){if(s) for(auto& r:s->rows) if(r.label==l) return &r; return nullptr;}
static double Sum(const HudSection* s){double t=0; for(auto& g:s->segments) t+=g.frac; return t;}
static bool HasSeg(const HudSection* s,int slot){for(auto& g:s->segments) if(g.slot==slot) return true; return false;}
// Sum of the token counts the text rows print ("~51.7k" -> 51700).
static double PrintedK(const HudRow* r){ if(!r) return 0; size_t t=r->value.find('~'); if(t==std::string::npos) return 0; double v=atof(r->value.c_str()+t+1); return r->value.find('k',t)!=std::string::npos && r->value.find('k',t)<r->value.find(' ',t+1)? v*1000: v; }
static const char* kHeader=
 "time\tmodel\treq_bytes\tprompt_tokens\test_tokens\tbytes_per_token\test_error_pct\telided"
 "\targs_elided\tsystem_bytes\ttools_bytes\tuser_bytes\tassistant_bytes\ttool_result_bytes\timage_bytes"
 "\treasoning_replay_bytes\tprefix_hash\tcache_control";
int main(){
 // New chat: nothing sent yet -> no "Filled by", draft stays under Context.
 { HudInputs in; in.ctxWindow=262144; in.ctxUsed=40; in.draftTokens=40;
   HudModel m=context_stats::BuildContextHudModel(in);
   T(!Find(m,"Filled by")); T(Row(Find(m,"Context"),"Draft (unsent)")); }

 // Live chat, exact split: parts + latest reply + draft add up to the meter.
 { HudInputs in; in.ctxWindow=262144; in.ctxBaseExact=true; in.draftTokens=200;
   in.requestPromptTokens=40000; in.ctxUsed=40000+1500+200;
   RequestBreakdown& r=in.request; r.totalBytes=170000;
   r.systemBytes=40000; r.toolsBytes=60000; r.userBytes=2000; r.assistantBytes=8000;
   r.toolResultBytes=30000; r.replayBytes=20000;
   HudModel m=context_stats::BuildContextHudModel(in);
   const HudSection* f=Find(m,"Filled by"); T(f);
   T(f->segments.size()==8 && f->rows.size()==8);
   T(std::fabs(Sum(f)-1.0)<1e-9);
   T(f->rightText.empty());
   // 40000 tok over 160000 bytes = 0.25 tok/byte
   EQ(Row(f,"Tool definitions")->value,"~15.0k   36%");
   EQ(Row(f,"System prompt")->value,"~10.0k   24%");
   EQ(Row(f,"Your messages")->value,"  ~500    1%");
   EQ(Row(f,"Reasoning replay")->value," ~5.0k   12%");
   EQ(Row(f,"Latest reply")->value," ~1.5k    4%");
   EQ(Row(f,"Draft (unsent)")->value,"  ~200   <1%");
   T(Row(f,"Tool definitions")->swatch==HudSegment::Tools);
   T(Row(f,"Draft (unsent)")->swatch==HudSegment::Draft);
   T(!Row(Find(m,"Context"),"Draft (unsent)"));          // not listed twice
   T(f->segments[0].slot==HudSegment::System && f->segments[7].slot==HudSegment::Draft);
   T(m.plainText.find("## Filled by")!=std::string::npos);
   T(m.plainText.find("  Tool definitions: ~15.0k   36%")!=std::string::npos); }

 // No server count: ~3 bytes/token, flagged as estimated.
 { HudInputs in; in.ctxWindow=8192; in.ctxUsed=1000;
   in.request.totalBytes=4000; in.request.systemBytes=3000; in.request.userBytes=600;
   HudModel m=context_stats::BuildContextHudModel(in);
   const HudSection* f=Find(m,"Filled by"); T(f);
   EQ(f->rightText,"estimated");
   EQ(Row(f,"System prompt")->value,"~1.0k   83%");
   T(!Row(f,"Latest reply")); }

 // Images: text priced by the heuristic, images get the remainder.
 { HudInputs in; in.ctxWindow=131072; in.ctxUsed=5000; in.ctxBaseExact=true; in.requestPromptTokens=5000;
   in.request.totalBytes=900000; in.request.systemBytes=6000; in.request.userBytes=3000;
   in.request.imageBytes=800000; in.request.imageCount=2;
   HudModel m=context_stats::BuildContextHudModel(in);
   const HudSection* f=Find(m,"Filled by"); T(f);
   EQ(Row(f,"Images")->value,"~2.0k   40% \xC2\xB7 2 images");
   EQ(f->rightText,"estimated"); T(std::fabs(Sum(f)-1.0)<1e-9); }

 // Reopened chat: breakdown from the log, no "Latest reply" guess.
 { std::string tsv=std::string(kHeader)+"\r\n"
     "2026-11-12 20:01:00\tgpt-6.1-sol\t150000\t40000\t50000\t3.750\t+25.0\t0\t0\t40000\t60000\t2000\t8000\t30000\t0\t0\t1a2b3c4d\t0\r\n"
     "2026-11-12 20:02:00\tgpt-6.1-sol\t171000\t46747\t57000\t3.658\t+21.9\t2\t1\t40000\t60000\t2100\t9000\t33000\t0\t21000\t1a2b3c4d\t0\r\n";
   context_stats::CalibrationRow row=context_stats::ParseLastCalibrationRow(tsv);
   T(row.ok); EQ(row.model,"gpt-6.1-sol"); T(row.promptTokens==46747);
   T(row.request.totalBytes==171000 && row.request.replayBytes==21000 && row.request.toolResultBytes==33000);
   T(row.request.elidedCount==2 && row.request.argsElidedCount==1);
   T(row.request.FixedOverheadBytes()==121000);
   HudInputs in; in.ctxWindow=262144; in.ctxUsed=47000; in.request=row.request;
   in.requestPromptTokens=row.promptTokens; in.requestFromLog=true;
   HudModel m=context_stats::BuildContextHudModel(in);
   const HudSection* f=Find(m,"Filled by"); T(f);
   EQ(f->rightText,"as of the last request"); T(!Row(f,"Latest reply"));
   T(Row(Find(m,"Context"),"Source")->value.find("chat reopened")!=std::string::npos);
   T(Row(Find(m,"Context"),"Trims old output at")->value.find("2 tool results, 1 tool call trimmed now")!=std::string::npos); }

 // Log edge cases.
 { // older header without the makeup columns, then the current header mid-file
   std::string old="time\tmodel\treq_bytes\tprompt_tokens\test_tokens\tbytes_per_token\test_error_pct\telided\n"
                   "2026-08-18 07:00:00\tqwen\t9000\t3000\t3000\t3.000\t+0.0\t0\n";
   T(!context_stats::ParseLastCalibrationRow(old).ok);
   std::string mixed=old+kHeader+"\n"
     "2026-11-12 20:02:00\tqwen\t9000\t3000\t3000\t3.000\t+0.0\t0\t0\t4000\t0\t500\t600\t700\t0\t0\t\t0\n";
   context_stats::CalibrationRow r=context_stats::ParseLastCalibrationRow(mixed);
   T(r.ok && r.request.systemBytes==4000 && r.request.toolsBytes==0);
   // a torn last line keeps the previous good row
   context_stats::CalibrationRow t=context_stats::ParseLastCalibrationRow(mixed+"2026-11-12 20:03:00\tqwen\t9100\t30");
   T(t.ok && t.promptTokens==3000);
   // image bytes in the log -> "images" without a made-up count
   std::string img=std::string(kHeader)+"\n"
     "2026-11-12 20:02:00\tqwen\t900000\t5000\t3000\t3.000\t+0.0\t0\t0\t6000\t0\t3000\t0\t0\t800000\t0\t\t0\n";
   context_stats::CalibrationRow ir=context_stats::ParseLastCalibrationRow(img);
   HudInputs in; in.ctxWindow=131072; in.ctxUsed=5000; in.request=ir.request;
   in.requestPromptTokens=ir.promptTokens; in.requestFromLog=true;
   HudModel m=context_stats::BuildContextHudModel(in);
   EQ(Row(Find(m,"Filled by"),"Images")->value,"~2.0k   40% \xC2\xB7 images");
   T(!context_stats::ParseLastCalibrationRow("").ok);
   T(!context_stats::ParseLastCalibrationRow("garbage\n1\t2\t3\n").ok); }

 // -- Fix 1: images when the text guess overshoots the prompt count --
 // Reopened chat (old log: image bytes, no count), 1/3 tok/byte would
 // price the text at ~58.0k against a 51,706-token prompt.
 { HudInputs in; in.ctxWindow=131072; in.ctxUsed=60100; in.requestFromLog=true;
   in.requestPromptTokens=51706;
   RequestBreakdown& r=in.request; r.totalBytes=520000;
   r.systemBytes=36600; r.toolsBytes=42600; r.userBytes=684; r.assistantBytes=48000;
   r.toolResultBytes=46200; r.imageBytes=300000; r.imageCount=1; r.imageCountKnown=false;
   HudModel m=context_stats::BuildContextHudModel(in);
   const HudSection* f=Find(m,"Filled by"); T(f);
   double text=0; for(const char* l:{"System prompt","Tool definitions","Your messages","Model replies","Tool results"}) text+=PrintedK(Row(f,l));
   T(std::fabs(text-51706)<=300);                       // parts add up to the count (display rounding)
   T(std::fabs(Sum(f)-1.0)<1e-9);
   T(!HasSeg(f,HudSegment::Images));                    // no zero-width image segment
   for(auto& g:f->segments) T(g.frac>0);
   const HudRow* img=Row(f,"Images"); T(img);
   T(img && img->value.find("not counted separately")!=std::string::npos);
   T(img && img->value.find('~')==std::string::npos);  // no made-up number
   T(img && img->swatch==-1 && img->tone==HudRow::Muted);
   EQ(f->rightText,"as of the last request \xC2\xB7 estimated");
   context_stats::TextPricing p=context_stats::PriceTextParts(r,51706,0);
   T(p.imagesFolded && !p.exact);
   T(std::fabs(p.tokensPerByte*(double)r.TextBytes()-51706.0)<1e-6); }

 // Same request, text priced by an earlier image-free request (3.5 B/tok):
 // text under the count, images get the rest and a real segment.
 { HudInputs in; in.ctxWindow=131072; in.ctxUsed=52000; in.requestFromLog=true;
   in.requestPromptTokens=51706; in.textBytesPerToken=3.5;
   RequestBreakdown& r=in.request; r.totalBytes=520000;
   r.systemBytes=36600; r.toolsBytes=42600; r.userBytes=684; r.assistantBytes=48000;
   r.toolResultBytes=46200; r.imageBytes=300000; r.imageCount=1; r.imageCountKnown=false;
   HudModel m=context_stats::BuildContextHudModel(in);
   const HudSection* f=Find(m,"Filled by"); T(f);
   const HudRow* img=Row(f,"Images"); T(img);
   // 174,084 text bytes / 3.5 = 49,738 tok; images 51,706 - 49,738 = 1,968
   EQ(img->value," ~2.0k    4% \xC2\xB7 images");
   T(img->swatch==HudSegment::Images && HasSeg(f,HudSegment::Images));
   T(std::fabs(Sum(f)-1.0)<1e-9);
   EQ(f->rightText,"as of the last request \xC2\xB7 estimated"); }

 // Images and no server count at all: nothing to split, say so.
 { HudInputs in; in.ctxWindow=131072; in.ctxUsed=5000;
   in.request.totalBytes=900000; in.request.systemBytes=6000; in.request.userBytes=3000;
   in.request.imageBytes=800000; in.request.imageCount=2;
   HudModel m=context_stats::BuildContextHudModel(in);
   const HudSection* f=Find(m,"Filled by"); T(f);
   const HudRow* img=Row(f,"Images"); T(img);
   T(img && img->value.find("not counted separately \xC2\xB7 2 images")!=std::string::npos);
   T(!HasSeg(f,HudSegment::Images)); T(std::fabs(Sum(f)-1.0)<1e-9);
   EQ(f->rightText,"estimated"); }

 // Reopened, no image, exact split: still just "as of the last request".
 // (covered above); reopened + not exact without images: no count logged.
 { HudInputs in; in.ctxWindow=8192; in.ctxUsed=1000; in.requestFromLog=true;
   in.request.totalBytes=4000; in.request.systemBytes=3000; in.request.userBytes=600;
   HudModel m=context_stats::BuildContextHudModel(in);
   EQ(Find(m,"Filled by")->rightText,"as of the last request \xC2\xB7 estimated"); }

 // Log: image_count and history_bytes columns (new, at the end), and the
 // text ratio of the newest image-free row for the same model.
 { std::string hdr=std::string(kHeader)+"\timage_count\thistory_bytes\n";
   std::string tsv=hdr+
     // image-free, same model: 174000 text bytes / 50000 tok = 3.48
     "2026-11-13 08:00:00\tqwen\t200000\t50000\t0\t4.0\t+0\t0\t0\t36000\t42000\t1000\t48000\t47000\t0\t0\t\t0\t0\t90000\n"
     // image-free, other model: must not be used
     "2026-11-13 08:01:00\tgemma\t200000\t40000\t0\t5.0\t+0\t0\t0\t36000\t42000\t1000\t48000\t47000\t0\t0\t\t0\t0\t90000\n"
     // last: qwen with 2 images
     "2026-11-13 08:02:00\tqwen\t520000\t51706\t0\t10.0\t+0\t1\t0\t36600\t42600\t684\t48000\t46200\t300000\t0\t\t0\t2\t96000\n";
   context_stats::CalibrationRow row=context_stats::ParseLastCalibrationRow(tsv);
   T(row.ok && row.request.imageCount==2 && row.request.imageCountKnown);
   T(row.request.historyBytes==96000); EQ(row.request.model,"qwen");
   T(std::fabs(row.textBytesPerToken-3.48)<1e-9);
   HudInputs in; in.ctxWindow=131072; in.ctxUsed=52000; in.request=row.request;
   in.requestPromptTokens=row.promptTokens; in.requestFromLog=true; in.textBytesPerToken=row.textBytesPerToken;
   HudModel m=context_stats::BuildContextHudModel(in);
   const HudRow* img=Row(Find(m,"Filled by"),"Images"); T(img);
   T(img && img->value.find("2 images")!=std::string::npos && img->value.find('~')!=std::string::npos);
   // an older log (no image_count): the count stays unknown
   context_stats::CalibrationRow old=context_stats::ParseLastCalibrationRow(std::string(kHeader)+"\n"
     "2026-11-12 20:02:00\tqwen\t900000\t5000\t3000\t3.000\t+0.0\t0\t0\t6000\t0\t3000\t0\t0\t800000\t0\t\t0\n");
   T(old.ok && old.request.imageCount==1 && !old.request.imageCountKnown && old.request.historyBytes==0);
   T(old.textBytesPerToken==0); }

 // -- Fix 2: the meter's anchored estimate --
 { // 54,755 prompt tokens; since then +1,200 history bytes at 0.25 tok/byte
   T(context_stats::AnchoredRequestTokens(54755,0.25,300000,301200)==55055);
   T(context_stats::AnchoredRequestTokens(54755,0.25,300000,300000)==54755);   // nothing new
   T(context_stats::AnchoredRequestTokens(1000,0.25,300000,280000)==0);        // never negative
   RequestBreakdown r; r.systemBytes=40000; r.toolsBytes=60000; r.userBytes=20000; r.replayBytes=20000;
   context_stats::TextPricing p=context_stats::PriceTextParts(r,35000,0);
   T(p.exact && std::fabs(p.tokensPerByte-0.25)<1e-12);
   p=context_stats::PriceTextParts(r,-1,4.0);                                 // no count: measured ratio
   T(!p.exact && std::fabs(p.tokensPerByte-0.25)<1e-12); }

 // -- think_blocks.h: length-only twin agrees with the stripper --
 { const char* cases[]={
     "", "plain answer", "<think>reasoning</think>\n\nanswer", "<think>a</think><think>b</think>  x",
     "<think>never closed", "answer then <think>cut off", "lead\n<think>r</think>\n tail",
     "leaked thinking</think>\nreal answer", "```\nquoted </think> in a fence\n```",
     "say `</think>` literally", "<thi<think>x</think>nk>y", "<think></think>", "  \n<think>r</think>",
     "<think>x</think></think>z", "<<think>>", "a</think>b<think>c</think>d" };
   for(const char* c:cases){ std::string s=c;
     if(lb_think::ThinkStrippedSize(s)!=lb_think::StripThinkBlocks(s).size()){
       printf("FAIL think size [%s]: %zu vs %zu\n",c,lb_think::ThinkStrippedSize(s),lb_think::StripThinkBlocks(s).size()); fails++; } }
   std::string big="<think>"+std::string(200000,'r')+"</think>\n\n"+std::string(3000,'v');
   T(lb_think::ThinkStrippedSize(big)==3000); }

 printf(fails? "%d FAILED\n":"all passed\n",fails); return fails?1:0;
}
