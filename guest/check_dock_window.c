// SPDX-License-Identifier: GPL-3.0-or-later
#include "dock_window.h"
#include "mac_dock.h"
#include <assert.h>
#include <stdio.h>

typedef struct { double left, right; unsigned calls; } StripBounds;
static bool strip_hit(void *ctx, double x) {
    StripBounds *s = ctx;
    ++s->calls;
    return x >= s->left && x < s->right;
}

static void check_minimized_slots(void) {
    // Restoring the second Terminal must not cover the first thumbnail.
    MineDockBadge known=mine_dock_badge(64,true), unknown=mine_dock_badge(64,false);
    assert(known.size==32 && known.x==32 && known.y==0);
    assert(unknown.size==54 && unknown.x==5 && unknown.y==5);
    assert(mine_dock_outline(64,1440,900).height==40);
    assert(mine_dock_outline(64,800,1000).width==51);
    assert(mine_dock_outline(64,0,0).height==43);
    for (int size=8; size<=128; size++) {
        for (int width=1; width<=4096; width*=2) {
            MineDockOutline box=mine_dock_outline(size,width,600);
            if (size<24) assert(!box.height && !box.width);
            else assert(box.height>=12 && box.height<=size && box.width>=17 && box.width<=size);
        }
        MineDockBadge badge=mine_dock_badge(size,true);
        assert(badge.x>=0 && badge.y>=0 && badge.size>0);
        assert(badge.x+badge.size<=size && badge.y+badge.size<=size);
        if (size<24) assert(badge.size==mine_dock_badge(size,false).size);
        else assert(badge.x+badge.size==size && !badge.y);
    }
    assert(mine_document_layer(true,true,true,false,false));
    assert(mine_document_layer(true,false,false,true,false));
    assert(mine_document_layer(false,false,false,true,true));
    assert(!mine_document_layer(true,false,true,false,false));
    assert(!mine_document_layer(true,true,false,false,false));
    assert(!mine_document_layer(false,true,true,true,false));
    assert(!mine_document_layer(false,false,false,false,true));
    // Pro S: Safari, Calculator, two Terminals, then an unobserved
    // panel. Restore Safari and Calculator, leaving 2 known + 1 unknown.
    MineDockGap gap={0};
    StripBounds strip={392,1528,0};
    assert(!mine_dock_gap(&gap,100,14,1920,426,392,68,strip_hit,&strip));
    assert(!mine_dock_gap(&gap,599,14,1920,426,392,68,strip_hit,&strip));
    assert(!strip.calls);
    assert(mine_dock_gap(&gap,600,14,1920,426,392,68,strip_hit,&strip)==1);
    assert(mine_dock_gap(&gap,850,14,1920,426,392,68,strip_hit,&strip)==1);
    assert(strip.calls==4);
    assert(!mine_dock_gap(&gap,880,14,1920,426,390,68,strip_hit,&strip));
    assert(!mine_dock_gap(&gap,900,14,1920,426,392,68,strip_hit,&strip));
    strip.right=1494;
    assert(!mine_dock_gap(&gap,1400,14,1920,426,392,68,strip_hit,&strip));
    strip.right=1528;
    assert(!mine_dock_gap(&gap,1900,15,1920,426,392,68,strip_hit,&strip));
    assert(!mine_dock_gap(&gap,100,15,1920,426,392,68,strip_hit,&strip));
    assert(mine_dock_gap(&gap,600,15,1920,460,392,68,strip_hit,&strip)==0);
    assert(mine_dock_gap(&gap,1100,15,1920,460,392,68,strip_hit,&strip)==2);
    assert(!mine_dock_gap(&gap,1200,15,1920,392,392,68,strip_hit,&strip));
    assert(!mine_dock_gap(&gap,1800,15,1920,358,392,68,strip_hit,&strip));
    assert(!mine_dock_gap(&gap,2400,15,1920,412,392,40,strip_hit,&strip));
    assert(!mine_dock_gap(&gap,3000,0,1920,426,392,68,strip_hit,&strip));
    assert(!mine_dock_gap(&gap,3600,15,1920,426,392,68,NULL,NULL));
    MineDockSlots slots={0};
    uint64_t ids[]={68,59,78,79,89};
    assert(mine_dock_slots(&slots,ids,4,1) && slots.count==5 && !slots.keys[4]);
    assert(mine_dock_slots(&slots,ids+2,2,1) && slots.count==3);
    assert(slots.keys[0]==78 && slots.keys[1]==79 && !slots.keys[2]);
    const MineDockStrip frame=mine_dock_strip(1920,64,10,1,0,slots.count);
    assert(frame.width==1136 && (1920-frame.width)/2==392);
    assert(mine_dock_slots(&slots,ids+2,3,1) && slots.count==4);
    assert(slots.keys[1]==79 && !slots.keys[2] && slots.keys[3]==89);
    assert(mine_dock_slots(&slots,ids+3,2,1) && slots.count==3 && !slots.keys[1]);
    assert(mine_dock_slots(&slots,ids+3,2,0) && slots.count==2 && slots.keys[1]==89);
    assert(!mine_dock_slots(&slots,ids,32,1) && !slots.count);
    puts("Dock: stable extra slots, symmetric edges, restore order and limits passed");
}

static void check_slide(int from,int to) {
    MineDockSlide slide={0};
    double last=from;
    unsigned calls=0, updates=0;
    for (int t=35;t<=420;t+=17) {
        double edge=from+(to-from)*(t<350 ? t/350. : 1);
        StripBounds strip={edge,1920-edge,0};
        double x=mine_dock_position(&slide,t*1000000ULL,1920,t<180 ? from : to,last,68,
                                    strip_hit,&strip,true);
        assert(x>=edge-3 && x<=edge+3 && ((to>from) ? x>=last : x<=last));
        if (t==35) assert(strip.calls==4);
        if (t>35 && last!=to && t<385) assert(!strip.calls);
        calls+=strip.calls;
        updates+=x!=last;
        last=x;
    }
    assert(!slide.start && last==to && calls<36 && updates>=16);
}

int main(void) {
    check_minimized_slots();
    check_slide(528,494);
    check_slide(494,528);
    MineDockSlide slide={0};
    StripBounds start={525,1395,0};
    double first=mine_dock_position(&slide,1,1920,528,528,68,strip_hit,&start,true);
    assert(slide.start && first==524 && start.calls==4);
    start=(StripBounds){528,1392,0};
    assert(mine_dock_position(&slide,54000001,1920,528,first,68,strip_hit,&start,true)==519);
    assert(!start.calls);
    assert(mine_dock_position(&slide,351000001,1920,528,520,68,strip_hit,&start,true)==528);
    assert(!slide.start);
    // A skipped last timer tick must not leave a hidden extra panel.
    start=(StripBounds){494,1426,0};
    slide=(MineDockSlide){528,525,494,1};
    assert(mine_dock_position(&slide,351000001,1920,528,495,68,strip_hit,&start,true)==494);
    assert(!slide.start && start.calls==2);
    assert(mine_dock_left(1920,494,495,68,strip_hit,&start,false)==494);
    assert(mine_dock_left(1920,494,493,68,strip_hit,&start,true)==494);
    start=(StripBounds){528,1392,0};
    assert(mine_dock_left(1920,494,527,68,strip_hit,&start,true)==528);
    // A late native frame must not make the overlay jump backwards.
    slide=(MineDockSlide){494,497,528,1};
    start=(StripBounds){522,1398,0};
    assert(mine_dock_position(&slide,301000001,1920,528,525,68,strip_hit,&start,true)==526);
    assert(mine_dock_position(&slide,321000001,1920,528,526,68,strip_hit,&start,true)==528);
    assert(!start.calls);
    assert(mine_dock_position(&slide,351000001,1920,528,528,68,strip_hit,&start,true)==528);
    start=(StripBounds){528,1392,0};
    assert(mine_dock_position(&slide,380000001,1920,528,528,68,strip_hit,&start,true)==528);
    assert(!slide.start);
    start=(StripBounds){460,1460,0};
    assert(mine_dock_position(&slide,90000001,1920,528,528,68,strip_hit,&start,true)==460);
    assert(!slide.start);
    // A second insertion can start before the previous 350 ms timer
    // expires when the first sample arrived 140 ms into the animation.
    slide=(MineDockSlide){528,514,494,1};
    assert(mine_dock_position(&slide,240000001,1920,494,494,68,strip_hit,&start,true)==460);
    assert(!slide.start);
    start=(StripBounds){524,1392,0};
    assert(mine_dock_position(&slide,240000001,1920,528,528,68,strip_hit,&start,true)==528);
    assert(!slide.start);
    StripBounds strip = {528,1392,0};
    assert(mine_dock_left(1920,528,528,68,strip_hit,&strip,false)==528 && strip.calls==2);
    double previous = 528;
    for (int x=527; x>=460; --x) {
        strip = (StripBounds){x,1920-x,0};
        double moved=mine_dock_left(1920,528,previous,68,strip_hit,&strip,true);
        assert(moved>=x-3 && moved<=x+3 && moved<=previous && strip.calls<=6);
        previous=moved;
    }
    assert(previous==460);
    for (int x=464; x<=528; x+=4) {
        strip = (StripBounds){x,1920-x,0};
        double moved=mine_dock_left(1920,528,previous,68,strip_hit,&strip,true);
        assert(moved>=x-3 && moved<=x+3 && moved>=previous && strip.calls<=6);
        previous=moved;
    }
    assert(previous==528);
    bool deferred=false;
    assert(!mine_defer_dock_layout(1,0,&deferred));
    assert(mine_defer_dock_layout(90000001,2,&deferred));
    assert(!mine_defer_dock_layout(90000002,3,&deferred));
    assert(!mine_defer_dock_layout(90000002,2,&deferred));
    assert(!mine_defer_dock_layout(1,2,&deferred));
    strip=(StripBounds){494,1426,0};
    assert(mine_dock_left(1920,460,460,68,strip_hit,&strip,false)==494);
    strip.right=1392;
    assert(mine_dock_left(1920,528,528,68,strip_hit,&strip,false)==528);
    // Observed sequence: 528 -> 522 -> 505, interrupted by a frame
    // change between left and right probes, then settling at 494.
    assert(mine_dock_left(1920,528,505,68,strip_hit,&strip,true)==505);
    assert(mine_dock_left(1920,528,505,68,strip_hit,&strip,false)==528);
    strip.right=1426;
    assert(mine_dock_left(1920,528,505,68,strip_hit,&strip,true)==494);
    strip=(StripBounds){0,1920,0};
    assert(mine_dock_left(1920,528,494,68,strip_hit,&strip,false)==528);
    strip=(StripBounds){0,0,0};
    assert(mine_dock_left(1920,528,494,68,strip_hit,&strip,false)==528);
    assert(mine_dock_left(1920,528,494,40,NULL,NULL,false)==528);
    puts("Dock: native tracking, missed slots, asymmetric and occluded bounds passed");
    MineDesktopHandoff desktop={0};
    assert(!mine_desktop_handoff(&desktop,1000,0,105,212,false,true));
    assert(!mine_desktop_handoff(&desktop,1749,0,105,212,false,true));
    assert(mine_desktop_handoff(&desktop,1750,0,105,212,false,true));
    assert(!mine_desktop_handoff(&desktop,3100,0,105,212,false,true));
    assert(mine_desktop_handoff(&desktop,3250,0,105,212,false,true));
    assert(!mine_desktop_handoff(&desktop,6000,0,105,212,false,true));
    // Post-login, a close/minimize with a live owner must never qualify.
    assert(!mine_desktop_handoff(&desktop,42000,270,270,212,false,false));
    assert(!mine_desktop_handoff(&desktop,42500,0,105,212,false,true));
    assert(!mine_desktop_handoff(&desktop,43500,0,105,212,false,true));
    assert(!mine_desktop_handoff(&desktop,44000,0,105,212,true,true));
    assert(!mine_desktop_handoff(&desktop,44800,0,105,212,true,false));
    assert(!mine_desktop_handoff(&desktop,45000,0,105,212,true,true));
    assert(!mine_desktop_handoff(&desktop,45750,0,105,214,true,true));
    assert(mine_desktop_handoff(&desktop,46500,0,105,214,true,true));
    assert(!mine_desktop_handoff(&desktop,48500,0,105,214,true,true));
    assert(!mine_desktop_handoff(&desktop,500,0,105,214,true,true));
    assert(!mine_desktop_handoff(&desktop,2000,0,105,214,true,true));
    // A window arriving or a change of foreground agent restarts the hold.
    desktop=(MineDesktopHandoff){0};
    assert(!mine_desktop_handoff(&desktop,1000,0,217,212,false,true));
    assert(!mine_desktop_handoff(&desktop,1800,0,217,212,false,false));
    assert(!mine_desktop_handoff(&desktop,1900,0,217,212,false,true));
    assert(!mine_desktop_handoff(&desktop,2700,0,105,212,false,true));
    assert(!mine_desktop_handoff(&desktop,3449,0,105,212,false,true));
    assert(mine_desktop_handoff(&desktop,3450,0,105,212,false,true));
    assert(!mine_desktop_handoff(&desktop,3800,212,212,212,false,true));
    assert(!mine_desktop_handoff(&desktop,4900,0,217,212,false,true));
    assert(!mine_desktop_handoff(&desktop,6000,0,217,212,false,true));
    // Late, unknown or ambiguous owners cannot initiate a login handoff.
    desktop=(MineDesktopHandoff){0};
    assert(!mine_desktop_handoff(&desktop,1000,0,0,212,false,true));
    assert(!mine_desktop_handoff(&desktop,2000,0,105,-1,false,true));
    assert(!mine_desktop_handoff(&desktop,37000,0,105,212,false,true));
    assert(!mine_desktop_handoff(&desktop,38000,0,105,212,false,true));
    MineDockEdge edge = {0};
    const unsigned hits[] = {3, 15, 7, 63, 0, 3, 3};
    for (unsigned i=0; i<7; i++) {
        uint64_t now = 100+250*i;
        assert(mine_sample_edge(&edge,now,40,296,84,1000,1068));
        mine_observe_edge(&edge,hits[i]);
        assert(mine_tile_action(&edge,now)==(i==6 ? MineNoTile :
                                             hits[i]==3 ? MineHoldTile : MineShowTile));
        assert(!mine_sample_edge(&edge,now+100,40,296,84,1000,1068));
    }
    assert(!mine_sample_edge(&edge,2000,40,296,84,1000,1068) && edge.matches==2);
    assert(mine_sample_edge(&edge,2100,40,297,84,1000,1068) && !edge.matches);
    mine_observe_edge(&edge,3);
    assert(!mine_sample_edge(&edge,6000,40,297,84,1000,1068));
    assert(mine_tile_action(&edge,6000)==MineShowTile);
    assert(mine_sample_edge(&edge,6200,40,297,85,1000,1068));
    assert(!mine_sample_edge(&edge,7000,40,297,85,1000,1010) && !edge.dock);
    for (unsigned i=0;i<=4;i++) {
        uint64_t now=8000+250*i;
        assert(mine_sample_edge(&edge,now,40,296,84,1000,1068));
        mine_observe_edge(&edge,3);
        assert(mine_tile_action(&edge,now)==(i<4 ? MineHoldTile : MineNoTile));
    }
    assert(mine_sample_edge(&edge,9300,40,266,70,1000,1068));
    mine_observe_edge(&edge,15);
    assert(mine_tile_action(&edge,9300)==MineShowTile);
    MineMenuHandoff handoff = {0};
    assert(!mine_menu_handoff(&handoff,1000,373,373,81,272,71,false,false));
    assert(!mine_menu_handoff(&handoff,1150,373,272,71,0,0,false,false));
    assert(!mine_menu_handoff(&handoff,1200,0,272,71,0,0,true,false));
    assert(!mine_menu_handoff(&handoff,1699,0,272,71,0,0,true,false));
    assert(mine_menu_handoff(&handoff,1700,0,272,71,0,0,true,false));
    assert(!mine_menu_handoff(&handoff,2700,0,272,71,0,0,true,false));
    for (int i=0;i<6;++i) {
        assert(!mine_menu_handoff(&handoff,1000,373,373,81,272,71,false,false));
        assert(!mine_menu_handoff(&handoff,1200,0,272,71,0,0,true,false));
        // Focus acquired, changed PID, tab change, interaction, stale scan, clock rollback.
        assert(!mine_menu_handoff(&handoff,i==4 ? 5001 : i==5 ? 900 : 1900,
                                  i==0 ? 280 : 0,i==1 ? 273 : 272,i==2 ? 72 : 71,
                                  0,0,true,i==3));
        assert(!handoff.owner);
    }
    MineDockStrip empty = mine_dock_strip(1920,64,10,0,0,0);
    assert(empty.width==864 && empty.step==68 && empty.size==64);
    MineDockStrip downloads = mine_dock_strip(1920,64,10,0,1,0);
    assert(downloads.width==932 && downloads.step==empty.step);
    assert(mine_dock_strip(1920,64,10,0,0,1).width==downloads.width);
    assert(sizeof(MineDockApp)==32);
    assert(!mine_miniature_owner(false,false,false,false));
    assert(mine_miniature_owner(false,false,false,true));
    assert(mine_miniature_owner(false,false,true,false));
    assert(mine_miniature_owner(false,true,false,false));
    assert(mine_miniature_owner(true,false,false,false));
    assert(mine_dock_strip(1920,64,10,1,0,1).width==1000);
    // Leaving Finder fullscreen for Safari must keep the 932 pt strip.
    assert(mine_fullscreen_space(0,0,1920,1280,1920,1280));
    assert(mine_fullscreen_space(0,0,1280,720,1280,720));
    assert(!mine_fullscreen_space(0,24,1920,1256,1920,1280));
    assert(!mine_fullscreen_space(0,0,1920,1200,1920,1280));
    assert(!mine_fullscreen_space(1,0,1920,1280,1920,1280));
    assert(!mine_fullscreen_space(0,-1,1920,1280,1920,1280));
    assert(!mine_fullscreen_space(0,0,0,0,0,0));
    for (int y=0;y<=30;y+=30) {
        assert(mine_space_toolbar(0,y,1920,88,1920,30));
        assert(!mine_space_toolbar(1,y,1920,88,1920,30));
        assert(!mine_space_toolbar(0,y,1919,88,1920,30));
        assert(!mine_space_toolbar(0,y,1920,436,1920,30));
    }
    assert(!mine_space_toolbar(0,31,1920,88,1920,30));
    assert(mine_space_excluded(true,true,true,true));
    assert(!mine_space_excluded(false,true,true,true));
    assert(mine_space_excluded(true,false,false,false));
    assert(!mine_space_excluded(true,false,false,true));
    assert(!mine_space_excluded(true,false,true,false));
    assert(!mine_space_excluded(false,false,false,false));
    // Finder 25 and 28 exchange the same frame. Safari 72 is independent.
    assert(mine_inactive_tab(false,false,false,true,true,true));
    assert(mine_inactive_tab(true,false,false,false,false,true));
    assert(mine_inactive_tab(false,false,false,true,false,false));
    assert(!mine_inactive_tab(false,false,false,true,false,true));
    assert(!mine_inactive_tab(false,false,false,false,false,true));
    assert(!mine_inactive_tab(false,true,false,true,true,true));
    assert(!mine_inactive_tab(false,false,true,true,true,false));
    assert(!mine_inactive_tab(false,false,false,false,true,true));
    assert(mine_recheck_restored(1,0,2,2));
    assert(!mine_recheck_restored(0,0,2,2));
    assert(!mine_recheck_restored(2,0,2,2));
    assert(!mine_recheck_restored(1,1,2,2));
    assert(!mine_recheck_restored(1,0,2,1));
    assert(!mine_recheck_restored(1,0,0,0));
    assert(mine_dock_strip(1920,64,10,1,2,1).width==1136);
    MineDockStrip crowded = mine_dock_strip(1280,64,18,3,2,4);
    assert(crowded.width<=1192.01 && crowded.size>=8 && crowded.step<68);
    assert(!mine_dock_strip(320,64,18,3,2,4).width);
    puts("Dock: empty stack, Downloads, multiple stacks, minimized and crowded layouts passed");
    // Pro S, Safari preferences retained at (660,426) after close.
    assert(mine_closed_panel(true,true,676-660,442-426));
    assert(!mine_closed_panel(true,true,696-660,442-426));
    assert(!mine_closed_panel(true,true,16,48));
    assert(!mine_closed_panel(false,true,16,16));
    assert(!mine_closed_panel(true,false,16,16));
    for (unsigned flags=0; flags<32; ++flags) {
        MineDesktopProcesses p = {flags & 1, flags & 2, flags & 4, flags & 8, flags & 16};
        assert(!mine_request_finder(p, 14));
        assert(mine_request_finder(p, 15) == (flags == 9));
        assert(!mine_request_finder(p, 30));
    }
    MineDockStartup boot = {0};
    assert(!mine_probe_dock(&boot, 10, false, false));
    assert(!mine_probe_dock(&boot, 12009, false, false));
    assert(mine_probe_dock(&boot, 12010, false, false));
    assert(!mine_request_dock(&boot, false, true, false));
    assert(!mine_request_dock(&boot, true, false, false));
    assert(!mine_request_dock(&boot, true, true, true));
    assert(!mine_probe_dock(&boot, 15009, false, false));
    assert(mine_probe_dock(&boot, 15010, false, false));
    assert(mine_request_dock(&boot, true, true, false));
    assert(!mine_request_dock(&boot, true, true, false));
    assert(!mine_probe_dock(&boot, 20010, false, false));
    boot = (MineDockStartup){0};
    assert(!mine_probe_dock(&boot, 10, false, false));
    for (unsigned i=0; i<3; ++i) {
        uint64_t now=12010+3000*i;
        assert(mine_probe_dock(&boot, now, false, false));
        assert(mine_request_dock(&boot, true, true, false));
        mine_dock_spawn_busy(&boot);
        assert(!mine_probe_dock(&boot, now+2999, false, false));
    }
    assert(!mine_probe_dock(&boot, 21010, false, false));
    assert(boot.attempts == 3);
    boot = (MineDockStartup){0};
    assert(!mine_probe_dock(&boot, 10, false, false));
    assert(mine_probe_dock(&boot, 12010, false, false));
    assert(mine_request_dock(&boot, true, true, false));
    mine_dock_spawn_busy(&boot);
    assert(!mine_probe_dock(&boot, 13010, true, false));
    assert(!mine_probe_dock(&boot, 15010, false, false));
    for (unsigned i=0; i<3; ++i) {
        boot = (MineDockStartup){0};
        assert(!mine_probe_dock(&boot, 10, i==0, i==1));
        assert(!mine_probe_dock(&boot, i==2 ? 60010 : 20010, false, false));
    }
    puts("Dock: bounded startup, missing process, Finder and auto-hide checks passed");
    for (int w=320; w<=2560; ++w) {
        for (size_t n=0; n<=100; ++n) {
            MineAppsLayout l=mine_apps_layout(w,480,n);
            assert(l.columns>=1 && l.columns<=10 && l.height>=480);
            assert(l.cell>=104 && l.icon>=48 && l.icon<=96);
            assert(l.columns*l.cell<=w+0.01);
            if (n) assert(l.top + ((n-1)/l.columns+1)*l.row <= l.height-7.99);
        }
    }
    MineAppsLayout grid=mine_apps_layout(1920,1280,59);
    assert(grid.columns==10 && grid.height==1280 && grid.icon>80);
    assert(mine_apps_layout(660,480,59).columns==6);
    puts("Apps grid: resize, fullscreen, empty and overflow passed");
    unsigned settle=0;
    assert(!mine_defer_apps_space(false,false,true,&settle));
    for (int pass=0; pass<3; ++pass) {
        assert(mine_defer_apps_space(true,false,true,&settle));
        if (pass!=2) {
            for (int i=0;i<40;++i) assert(mine_defer_apps_space(false,true,true,&settle));
            if (pass==0) assert(mine_defer_apps_space(true,true,true,&settle));
        }
        // Exit, switch back to the original Space, or failed entry.
        for (int i=0;i<2;++i) assert(mine_defer_apps_space(false,pass==1,false,&settle));
        assert(!mine_defer_apps_space(false,pass==1,false,&settle));
    }
    puts("Dock: fullscreen grid, close, inactive Space, failed entry and resume passed");
    unsigned skipped=0;
    assert(!mine_defer_dock_scan(false,true,&skipped));
    for (int pass=0;pass<4;++pass) {
        for (int i=0;i<11;++i) assert(mine_defer_dock_scan(true,true,&skipped));
        assert(!mine_defer_dock_scan(true,true,&skipped));
    }
    assert(mine_defer_dock_scan(true,true,&skipped));
    assert(!mine_defer_dock_scan(true,false,&skipped) && !skipped);
    assert(!mine_forget_window(10,10,true));
    assert(!mine_forget_window(10,0,false));
    assert(mine_forget_window(10,0,true));
    assert(mine_forget_window(10,11,false));
    MineDockCandidate candidate={0};
    const uint64_t ms=1000000ull;
    // A launch with a failed pane never displayed a document. Do not
    // shift the entire overlay by half a tile, even after a long wait.
    for (int elapsed=0;elapsed<=120000;elapsed+=250)
        assert(!mine_restore_candidate(&candidate,false,false,281,(2336+elapsed)*ms));
    assert(!candidate.pid);
    // A previously minimized pinned document may return well after login.
    // Losing the match (a second window consumed it, or the bounds changed)
    // must cancel an in-flight candidate.
    assert(!mine_restore_candidate(&candidate,true,false,281,130000*ms));
    assert(!mine_restore_candidate(&candidate,false,false,281,131500*ms));
    assert(!candidate.pid);
    assert(!mine_restore_candidate(&candidate,true,false,281,132000*ms));
    assert(mine_restore_candidate(&candidate,true,false,281,133500*ms));
    assert(!mine_restore_candidate(&candidate,true,true,281,133600*ms));
    assert(!candidate.pid);
    // The Pro S login left an unmatched 920 x 436 Finder tab offscreen.
    // It must never reserve half a step on either side of the native strip.
    assert(!mine_restore_candidate(&candidate,false,false,210,22000*ms));
    assert(!mine_restore_candidate(&candidate,false,false,210,23500*ms));
    assert(!mine_restore_candidate(&candidate,false,false,210,45000*ms));
    assert(!candidate.pid);
    assert(!mine_restore_candidate(&candidate,true,false,10,22000*ms));
    assert(!mine_restore_candidate(&candidate,true,false,10,23499*ms));
    assert(mine_restore_candidate(&candidate,true,false,10,23500*ms));
    assert(!mine_restore_candidate(&candidate,true,false,11,23600*ms));
    assert(!mine_restore_candidate(&candidate,true,false,11,23590*ms));
    assert(!mine_restore_candidate(&candidate,true,true,11,26000*ms));
    assert(!candidate.pid);
    puts("Dock: Settings startup, cold restoration, login, clock rollback, hidden and reused windows passed");
    puts("Dock: held button, bounded refresh, release, layer transition, closed and reused IDs passed");
    // Already observed Finder document, minimized, then overlapped,
    // uncovered and restored while the larger window is being dragged.
    const bool shown[] = {true, false, false, false, true, true};
    const bool attached[] = {false, false, true, false, true, false};
    bool document=false, panel=false;
    for (int i=0; i<6; ++i) {
        panel=mine_toolbar_panel(document,panel,shown[i],attached[i],i!=0);
        document=!panel;
        assert(document);
    }
    // A new suggestion panel must stay excluded when dismissed. A visible
    // resize can turn it into a document. A new owner has no prior identity.
    for (int seeded=0; seeded<=1; ++seeded) {
        assert(mine_toolbar_panel(false,false,true,true,seeded));
        assert(mine_toolbar_panel(false,true,false,false,seeded));
        assert(!mine_toolbar_panel(false,true,true,false,seeded));
        assert(!mine_toolbar_panel(false,false,false,false,seeded));
    }
    // Cold restore of a minimized document inside a larger Finder window.
    assert(!mine_toolbar_panel(false,false,false,true,false));
    assert(!mine_toolbar_panel(true,false,false,true,true));
    assert(mine_toolbar_panel(false,false,false,true,true));
    assert(mine_toolbar_panel(false,true,false,true,false));
    puts("Dock: minimize, overlap, restore, hidden toolbar, resize and owner reuse passed");
}
