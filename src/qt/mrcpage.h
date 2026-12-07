// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_MRCPAGE_H
#define BITCOIN_QT_MRCPAGE_H

#include <vector>

//!
//! \file mrcpage.h
//! \brief The front-end-agnostic presentation contract of the MRC tab.
//!
//! This header is the contract between the MRC page and whichever front end
//! presents the tab: the Qt Widgets front end today (MrcTabPage), QML later.
//! It defines the page structure - the section order and the controls - and
//! carries no data: the history rows and their per-claim fee split live in
//! the widget-free view model qt/mrchistoryrows.{h,cpp}, and every figure
//! they show resolves node-side through interfaces::MRC::getBlockMrcFees.
//! It includes no QWidget header.
//!
//! Translation stays in the front end: the rows' type strings and the fee
//! line captions are chosen by the front end from the row kind and the fee
//! fields, never stored translated (or untranslated) here.
//!

//! The MRC page's sections, in display order. The front end maps each id to
//! its title: "Queue & fees" for QueueFees and "MRC History" for History (the
//! two owner-approved headers); Controls has no title.
//!
//! ClaimTiming is an extension point, not a rendered section: the
//! claim-decision timing rows (claim cooldown status, fee fits next block's
//! pay slots, "Time until a claim pays a positive amount" vs "Estimated time
//! to stake (63% chance)") need MRC snapshot timing fields that do not exist
//! on this base; they are on the widgets track (PR #3618) and land at the
//! free MRCSnapshot ordinals @18 onward. A front end must not render
//! ClaimTiming until those fields are reachable through interfaces::MRC;
//! this base deliberately renders the tab without them rather than inventing
//! the data.
enum class MrcPageSection
{
    QueueFees,
    ClaimTiming,
    Controls,
    History
};

//! The sections the MRC page defines, in display order. ClaimTiming sits
//! between QueueFees and Controls as the extension point (see above).
std::vector<MrcPageSection> MrcPageSections();

//! The controls the MRC page's controls row defines (the owner-approved
//! prototype set: no OK/Close). The front end instantiates and wires them.
enum class MrcControl
{
    FeeBoostField,   //!< the "MRC Fee Boost" amount field
    UpdateButton,    //!< asks the node to push its MRC state now
    SubmitButton,    //!< submits the claim under the confirmed terms
    WarningMarker    //!< marker with the refusal/error text as its detail
};

#endif // BITCOIN_QT_MRCPAGE_H
