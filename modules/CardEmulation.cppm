module;

#include <huxerui/nfc_card_emulation.h>

export module NFC.CardEmulation;

export namespace huxerui::nfc::card_emulation {
  using huxerui::nfc::card_emulation::Callbacks;
  using huxerui::nfc::card_emulation::Capabilities;
  using huxerui::nfc::card_emulation::Command;
  using huxerui::nfc::card_emulation::Install;
  using huxerui::nfc::card_emulation::Options;
  using huxerui::nfc::card_emulation::QueryCapabilitiesAsync;
  using huxerui::nfc::card_emulation::Session;
  using huxerui::nfc::card_emulation::StartAsync;
}
