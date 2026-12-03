package org.huxerui.lib.nfc;

import android.nfc.cardemulation.HostApduService;
import android.os.Bundle;

/** Host entry point declared by applications that opt into card emulation. */
public final class NfcHostApduService extends HostApduService {
    private EmulationModule owner;

    @Override public byte[] processCommandApdu(byte[] command, Bundle extras) {
        EmulationModule active = EmulationModule.active();
        if (active == null || !active.receive(this, command)) return new byte[] {0x69, (byte) 0x85};
        owner = active;
        return null;
    }

    @Override public void onDeactivated(int reason) {
        if (owner != null) owner.linkEnded(this);
        owner = null;
    }

    @Override public void onDestroy() {
        onDeactivated(HostApduService.DEACTIVATION_LINK_LOSS);
        super.onDestroy();
    }
}
