// lb_bongo_llama.h
// The typing llama: an optional little mascot that sits on the message box
// and stands in for the model, doing what the model is doing:
//
//   rest    nothing running: one hoof on the keyboard, one on the mouse
//   think   waiting for text: looks up, with dots
//   type    text is arriving: both hooves tap the keys
//   mouse   a tool is running: moves the mouse around and clicks
//
// The llama is a set of vector parts traced from its concept art (kParts
// below), so it stays sharp at any DPI, moves limb by limb, and takes the
// theme's accent colour.  The website draws the same parts as SVG.
//
// It costs nothing at rest: the animation timer only runs while a reply is
// in progress, and it only repaints its own small panel.
#pragma once

#include <wx/wx.h>
#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <cmath>
#include <cstring>
#include <memory>
#include "theme.h"

class BongoLlama : public wxPanel
{
public:
    BongoLlama(wxWindow* parent, const ThemeData& theme)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE)
        , m_timer(this)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetMinSize(FromDIP(wxSize(kW, kH)));
        ApplyTheme(theme);
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) { Paint(); });
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) { Tick(); }, m_timer.GetId());
    }

    void ApplyTheme(const ThemeData& t)
    {
        SetBackgroundColour(t.bgMain);   // part of the chat, above the composer
        m_accent = t.accentButton;
        m_desk   = t.textMuted;
        Refresh();
    }

    // The panel spans the whole row so its background joins the chat; the
    // llama itself stands this far from the left edge.
    void SetInset(int px)
    {
        if (m_inset == px) return;
        m_inset = px;
        Refresh();
    }

    // A reply started or ended.
    void SetBusy(bool busy)
    {
        m_busy = busy;
        m_sinceText = kQuiet;
        if (!busy) { m_tool = false; m_hold = 0; }
        if (busy && IsShown()) { if (!m_timer.IsRunning()) m_timer.Start(kFrameMs); }
        else m_timer.Stop();
        m_pose = busy ? Pose::Think : Pose::Rest;
        Refresh();
    }

    // Text arrived.  Calls may come far faster than hooves can move; the
    // timer sets the pace.
    void Tap() { m_sinceText = 0; }

    // A tool started or finished.  Quick tools still get a short, visible
    // turn at the mouse instead of a flicker.
    void SetToolRunning(bool running)
    {
        m_tool = running;
        if (running) m_hold = kMinMouseFrames;
    }

private:
    enum class Pose { Rest, Think, Type, Mouse };

    static constexpr int kW = 146, kH = 102;     // DIP
    static constexpr int kFrameMs = 70;
    static constexpr int kQuiet = 6;             // frames without text
    static constexpr int kMinMouseFrames = 14;   // about a second

    void Tick()
    {
        ++m_frame;
        const Pose before = m_pose;
        if (m_sinceText < kQuiet)     { ++m_sinceText; m_pose = Pose::Type; m_hold = 0; }
        else if (m_tool || m_hold > 0) { if (m_hold > 0) --m_hold; m_pose = Pose::Mouse; }
        else                            m_pose = Pose::Think;
        // The dots change every sixth frame; everything else moves each frame.
        if (m_pose != Pose::Think || before != m_pose || m_frame % 6 == 0)
            RefreshRect(wxRect(m_inset, 0, FromDIP(kW), GetClientSize().y), false);
    }

    void Paint()
    {
        wxAutoBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(GetBackgroundColour()));
        dc.Clear();
        std::unique_ptr<wxGraphicsContext> gc(
            wxGraphicsContext::CreateFromUnknownDC(dc));
        if (!gc) return;
        // Art units: the sheet's own pixels, 50..716 across, 22..478 down.
        const double s = FromDIP(kW) / 666.0;
        gc->Translate(m_inset, 0);
        gc->Scale(s, s);
        gc->Translate(-50, -22);

        const int  f    = m_frame / 2;           // limbs move every other frame
        const bool left = f % 2 == 0;            // typing: which hoof is down
        const bool type = m_pose == Pose::Type;
        double fx = 0, fy = 0, turn = 0;         // face
        double tx = 0, ty = 0;                   // wool tuft
        double mx = 0, my = 0;                   // mouse and the hoof on it
        switch (m_pose) {
        case Pose::Rest:  break;
        case Pose::Type:  fx = 10; fy = left ? -12 : -16; ty = left ? 2 : -2; break;
        case Pose::Think: fx = 8; fy = -30; turn = 8; tx = 22; ty = -8; break;
        case Pose::Mouse:
            fx = -48; fy = 8; turn = 5; tx = -16;
            mx = 26 * std::sin(m_frame * 0.42);
            my = 9 * std::sin(m_frame * 0.71);
            break;
        }

        Part(*gc, "ears");
        Part(*gc, "body");
        gc->PushState();
        gc->Translate(364 + fx, 262 + fy);
        gc->Rotate(turn * 3.14159265 / 180);
        gc->Translate(-364, -262);
        Part(*gc, "face");
        Part(*gc, "eyes");
        gc->PopState();
        Part(*gc, "tuft", tx, ty);
        Part(*gc, "desk");
        Part(*gc, "mat");
        Part(*gc, "mouse", mx, my);
        Part(*gc, "board");
        const int key = f / 2 * 2 % 3;           // right hoof wanders over the keys
        const int lit = !type ? -1 : left ? 7 + (f / 2) % 2 : 4 + key;
        for (int k = 0; k < 14; ++k) {
            const char name[] = { 'k', static_cast<char>(k < 10 ? '0' + k : '1'),
                                  static_cast<char>(k < 10 ? 0 : '0' + k - 10), 0 };
            Part(*gc, name, 0, 0, k == lit);
        }

        // Limbs.  "arm" is drawn over the keyboard; the same shape, moved,
        // is the one on the mouse.
        if (type) {
            Part(*gc, "arm", key * 30, key * 4 + (left ? -30 : 4));
            if (left) Part(*gc, "arm", -183, -2);
            else    { Part(*gc, "wave"); Part(*gc, "sparks"); }
        } else {
            Part(*gc, "arm");
            if (m_pose == Pose::Think) Part(*gc, "chin");
            else                       Part(*gc, "arm", -326 + mx, -18 + my);
        }
        if (m_pose == Pose::Mouse && m_frame % 12 < 4) Part(*gc, "clicks", mx, my);
        if (m_pose == Pose::Think) {
            Part(*gc, "dot0");
            if (m_frame / 6 % 3 > 0) Part(*gc, "dot1");
            if (m_frame / 6 % 3 > 1) Part(*gc, "dot2");
        }
    }

    // ── Artwork ─────────────────────────────────────────────────
    struct Shape { const char *part, *path, *fill, *stroke; double width; };

    wxColour Named(const char* n) const
    {
        const auto is = [n](const char* s) { return std::strcmp(n, s) == 0; };
        if (is("cream"))  return wxColour(253, 245, 232);
        if (is("muzzle")) return wxColour(252, 226, 190);
        if (is("pink"))   return wxColour(254, 197, 172);
        if (is("hoof"))   return wxColour(112, 78, 58);
        if (is("white") || is("key")) return wxColour(253, 252, 250);
        if (is("gray"))   return wxColour(217, 216, 214);
        if (is("bed"))    return wxColour(118, 118, 120);
        if (is("accent")) return m_accent;
        if (is("desk") || is("tick")) return m_desk;
        return wxColour(16, 14, 14);     // ink
    }

    void Part(wxGraphicsContext& gc, const char* name,
              double dx = 0, double dy = 0, bool lit = false) const
    {
        gc.PushState();
        gc.Translate(dx, dy);
        for (const Shape& s : kParts) {
            if (std::strcmp(s.part, name) != 0) continue;
            wxGraphicsPath p = gc.CreatePath();
            Trace(p, s.path);
            if (*s.fill) {
                gc.SetBrush(wxBrush(lit ? m_accent : Named(s.fill)));
                gc.FillPath(p);
            }
            if (*s.stroke) {
                gc.SetPen(gc.CreatePen(wxGraphicsPenInfo(Named(s.stroke), s.width)
                    .Cap(wxCAP_ROUND).Join(wxJOIN_ROUND)));
                gc.StrokePath(p);
            }
        }
        gc.PopState();
    }

    // Reads the M / L / C / Z subset of SVG paths, absolute coordinates.
    static void Trace(wxGraphicsPath& path, const char* c)
    {
        const auto num = [&c]() {
            // strtod follows the C locale's decimal sign; the art does not.
            double v = 0, scale = 1;
            bool neg = false, frac = false;
            while (*c == ' ') ++c;
            if (*c == '-') { neg = true; ++c; }
            for (; (*c >= '0' && *c <= '9') || *c == '.'; ++c) {
                if (*c == '.') { frac = true; continue; }
                v = v * 10 + (*c - '0');
                if (frac) scale *= 10;
            }
            return (neg ? -v : v) / scale;
        };
        while (*c) {
            const char op = *c++;
            if (op == 'M') { const double x = num(), y = num(); path.MoveToPoint(x, y); }
            else if (op == 'L') { const double x = num(), y = num(); path.AddLineToPoint(x, y); }
            else if (op == 'C') {
                const double a = num(), b = num(), d = num(), e = num(), x = num(), y = num();
                path.AddCurveToPoint(a, b, d, e, x, y);
            }
            else if (op == 'Z') path.CloseSubpath();
        }
    }

    // Drawing order inside a part is top to bottom.
    static constexpr Shape kParts[] = {
        { "ears", "M 257 200 C 222 160 212 105 232 66 C 252 26 284 26 302 66 C 312 90 316 125 315 150 Z", "cream", "ink", 9 },
        { "ears", "M 263 184 C 240 160 233 115 246 84 C 258 48 280 48 290 84 C 298 115 295 155 288 184 Z", "pink", "", 9 },
        { "ears", "M 473 140 C 473 95 490 45 520 38 C 552 32 578 90 571 140 C 568 165 558 185 547 200 L 490 200 Z", "cream", "ink", 9 },
        { "ears", "M 498 184 C 488 140 495 85 514 65 C 530 50 548 85 550 120 C 550 150 540 172 530 186 Z", "pink", "", 9 },
        { "body", "M 152 307 C 134 275 150 240 191 236 C 197 206 224 190 254 200 C 266 180 285 172 306 174 L 490 187 C 525 183 552 196 560 224 C 588 222 604 243 598 271 C 622 275 626 296 617 311 C 640 313 646 333 638 348 C 648 350 648 362 644 371 Z", "cream", "ink", 9 },
        { "tuft", "M 314 147 C 325 138 336 137 347 140 C 354 113 374 104 395 105 C 418 105 435 118 442 133 C 470 124 500 150 497 175 C 493 206 465 216 447 205 C 430 220 416 222 405 220 C 388 218 376 211 370 203 C 350 216 325 212 312 195 C 300 178 304 155 314 147 Z", "cream", "ink", 9 },
        { "tuft", "M 442 133 C 424 141 420 158 430 168 C 440 178 456 172 455 160 C 455 156 453 154 450 155", "", "ink", 9 },
        { "tuft", "M 372 206 C 370 201 369 198 368 195", "", "ink", 9 },
        { "face", "M 323 269 C 323 252.4 341.4 239 364 239 C 386.6 239 405 252.4 405 269 C 405 285.6 386.6 299 364 299 C 341.4 299 323 285.6 323 269 Z", "muzzle", "", 9 },
        { "face", "M 353 251 C 360 249 370 250 376 254 C 374 260 367 262 363 266 C 359 262 353 257 353 251 Z", "ink", "ink", 5 },
        { "face", "M 339 268 C 341 281 359 283 363 268 C 364 284 381 284 386 273", "", "ink", 7 },
        { "eyes", "M 282.5 246 C 282.5 239.1 288.1 233.5 295 233.5 C 301.9 233.5 307.5 239.1 307.5 246 C 307.5 252.9 301.9 258.5 295 258.5 C 288.1 258.5 282.5 252.9 282.5 246 Z", "ink", "", 9 },
        { "eyes", "M 433.5 264 C 433.5 257.1 439.1 251.5 446 251.5 C 452.9 251.5 458.5 257.1 458.5 264 C 458.5 270.9 452.9 276.5 446 276.5 C 439.1 276.5 433.5 270.9 433.5 264 Z", "ink", "", 9 },
        { "desk", "M 56 292 L 709 380", "", "desk", 9 },
        { "mat", "M 127 330 C 135 324 145 323 155 326 L 285 351 C 299 354 302 364 294 373 L 242 425 C 236 432 228 434 218 432 L 66 398 C 54 395 53 386 60 379 Z", "accent", "ink", 7 },
        { "mouse", "M 148 360 C 137 372 138 388 152 395 C 170 405 195 398 212 387 C 232 374 241 360 232 351 C 220 337 170 335 148 360 Z", "white", "ink", 9 },
        { "mouse", "M 162 397 C 162 380 172 370 192 354", "", "ink", 6 },
        { "board", "M 333 357 C 338 353 345 352 352 353 L 610 384 C 620 386 622 394 617 402 L 590 458 C 584 470 576 474 564 472 L 294 433 C 282 431 279 420 286 411 Z", "white", "", 9 },
        { "board", "M 283 416 L 566 457 C 578 458 585 452 590 444 L 590 458 C 584 470 576 474 564 472 L 294 433 C 284 431 281 424 283 416 Z", "gray", "", 9 },
        { "board", "M 350 364 L 592 394 C 600 396 600 402 596 408 L 578 442 C 575 449 570 450 563 449 L 312 411 C 306 410 306 403 310 399 Z", "bed", "", 9 },
        { "board", "M 333 357 C 338 353 345 352 352 353 L 610 384 C 620 386 622 394 617 402 L 590 458 C 584 470 576 474 564 472 L 294 433 C 282 431 279 420 286 411 Z", "", "ink", 9 },
        { "k0", "M 352.1 371.0 L 381.1 374.6 L 366.8 389.8 L 337.1 385.7 Z", "key", "", 9 },
        { "k1", "M 386.7 375.3 L 415.7 379.0 L 402.2 394.6 L 372.5 390.6 Z", "key", "", 9 },
        { "k2", "M 421.3 379.6 L 450.4 383.3 L 437.6 399.5 L 407.9 395.4 Z", "key", "", 9 },
        { "k3", "M 455.9 384.0 L 485.0 387.6 L 473.0 404.4 L 443.3 400.3 Z", "key", "", 9 },
        { "k4", "M 490.5 388.3 L 519.6 391.9 L 508.5 409.2 L 478.7 405.1 Z", "key", "", 9 },
        { "k5", "M 525.1 392.6 L 554.2 396.2 L 543.9 414.1 L 514.1 410.0 Z", "key", "", 9 },
        { "k6", "M 559.7 396.9 L 588.8 400.5 L 579.3 419.0 L 549.5 414.9 Z", "key", "", 9 },
        { "k7", "M 333.6 389.1 L 363.5 393.3 L 349.2 408.4 L 318.6 403.8 Z", "key", "", 9 },
        { "k8", "M 369.2 394.1 L 399.1 398.3 L 385.6 414.0 L 355.0 409.3 Z", "key", "", 9 },
        { "k9", "M 404.8 399.1 L 434.7 403.3 L 422.0 419.5 L 391.4 414.9 Z", "key", "", 9 },
        { "k10", "M 440.4 404.1 L 470.3 408.3 L 458.4 425.1 L 427.8 420.4 Z", "key", "", 9 },
        { "k11", "M 476.0 409.1 L 505.9 413.3 L 494.7 430.6 L 464.2 425.9 Z", "key", "", 9 },
        { "k12", "M 511.6 414.1 L 541.5 418.3 L 531.1 436.2 L 500.6 431.5 Z", "key", "", 9 },
        { "k13", "M 547.2 419.1 L 577.1 423.3 L 567.5 441.7 L 537.0 437.0 Z", "key", "", 9 },
        { "arm", "M 466 352 C 456 332 462 313 475 312 C 480 300 491 293 500 294 C 512 284 530 285 542 296 C 565 302 576 325 566 345 C 560 358 550 365 541 364 Z", "cream", "ink", 9 },
        { "arm", "M 466 354 C 478 335 527 334 543 361 C 547 371 534 385 512 385 C 503 385 498 381 495 377 C 484 388 462 380 466 354 Z", "hoof", "ink", 9 },
        { "arm", "M 500 357 C 496 365 495 371 495 377", "", "ink", 6 },
        { "wave", "M 201 312 C 188 295 178 285 176 275 C 165 270 160 262 165 240 C 152 225 152 208 163 198 L 235 192 C 252 205 258 225 254 248 C 256 268 270 280 266 314 Z", "cream", "", 9 },
        { "wave", "M 201 312 C 188 295 178 285 176 275 C 165 270 160 262 165 240 C 152 225 152 208 163 198", "", "ink", 9 },
        { "wave", "M 235 192 C 252 205 258 225 254 248 C 256 268 272 282 266 306", "", "ink", 9 },
        { "wave", "M 166 191 C 160 165 178 151 200 156 C 225 149 241 170 235 189 C 225 206 175 208 166 191 Z", "hoof", "ink", 9 },
        { "wave", "M 199 157 C 198 166 199 175 202 185", "", "ink", 6 },
        { "chin", "M 293 256 C 308 235 343 228 345 255 C 345 270 337 283 329 290 Z", "hoof", "ink", 9 },
        { "chin", "M 220 318 C 213 300 225 285 243 285 C 248 275 255 268 262 270 C 270 256 285 250 297 258 C 318 265 335 285 335 297 C 337 312 325 320 322 322 C 318 335 300 338 290 337 C 260 338 235 333 220 318 Z", "cream", "ink", 9 },
        { "clicks", "M 122 340 L 96 336", "", "tick", 7 },
        { "clicks", "M 112 358 L 84 354", "", "tick", 7 },
        { "sparks", "M 152 172 L 128 166", "", "tick", 7 },
        { "sparks", "M 160 148 L 140 130", "", "tick", 7 },
        { "sparks", "M 180 132 L 170 108", "", "tick", 7 },
        { "dot0", "M 593 120 C 593 113.9 597.9 109 604 109 C 610.1 109 615 113.9 615 120 C 615 126.1 610.1 131 604 131 C 597.9 131 593 126.1 593 120 Z", "accent", "", 9 },
        { "dot1", "M 629 120 C 629 113.9 633.9 109 640 109 C 646.1 109 651 113.9 651 120 C 651 126.1 646.1 131 640 131 C 633.9 131 629 126.1 629 120 Z", "accent", "", 9 },
        { "dot2", "M 665 120 C 665 113.9 669.9 109 676 109 C 682.1 109 687 113.9 687 120 C 687 126.1 682.1 131 676 131 C 669.9 131 665 126.1 665 120 Z", "accent", "", 9 },
    };

    wxTimer  m_timer;
    wxColour m_accent, m_desk;
    Pose m_pose = Pose::Rest;
    bool m_busy = false;
    bool m_tool = false;
    int  m_hold = 0;
    int  m_frame = 0;
    int  m_inset = 24;
    int  m_sinceText = kQuiet;
};
