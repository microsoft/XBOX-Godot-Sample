using System;
using System.Threading.Tasks;
using Godot;
using GodotPlayFab.Internal;

namespace GodotPlayFab.Types;

public sealed class PlayFabPartyNetwork : PlayFabObject
{
    internal PlayFabPartyNetwork(GodotObject o) : base(o)
    {
    }

    public static PlayFabPartyNetwork From(GodotObject o) => o == null ? null : new PlayFabPartyNetwork(o);

    private Action<PlayFabPartyNetworkStateChange> _stateChanged;
    private Callable _stateChangedCallable;

    public event Action<PlayFabPartyNetworkStateChange> StateChanged
    {
        add => AddSignal(ref _stateChanged, value, "state_changed", ref _stateChangedCallable,
            () => Callable.From((Variant a0) =>
                _stateChanged?.Invoke(PlayFabPartyNetworkStateChange.From(a0.AsGodotObject()))));
        remove => RemoveSignal(ref _stateChanged, value, "state_changed", ref _stateChangedCallable);
    }

    public string NetworkId => GetString("network_id");

    public string Descriptor => GetString("descriptor");

    public int State => GetInt32("state");

    public PlayFabUser LocalUser => PlayFabUser.From(GetObject("local_user"));

    public PlayFabPartyPeer LocalPeer => PlayFabPartyPeer.From(GetObject("local_peer"));

    public PlayFabPartyChatControl LocalChatControl => PlayFabPartyChatControl.From(GetObject("local_chat_control"));

    public bool IsHost => GetBool("is_host");

    public string GetNetworkId() =>
        Call("get_network_id").AsString();

    public string GetDescriptor() =>
        Call("get_descriptor").AsString();

    public int GetState() =>
        Call("get_state").AsInt32();

    public PlayFabUser GetLocalUser() =>
        PlayFabUser.From(Call("get_local_user").AsGodotObject());

    public PlayFabPartyPeer GetLocalPeer() =>
        PlayFabPartyPeer.From(Call("get_local_peer").AsGodotObject());

    public PlayFabPartyChatControl GetLocalChatControl() =>
        PlayFabPartyChatControl.From(Call("get_local_chat_control").AsGodotObject());

    public bool IsHostNetwork() =>
        Call("is_host_network").AsBool();

    public Task<PlayFabResult> LeaveAsync() =>
        CallResultAsync("leave_async");

    /// <summary>
    /// Live transport statistics keyed by lower snake case statistic name. Pass
    /// PlayFabParty.NetworkStatistic values to fetch a subset; null or empty
    /// returns all of them.
    /// </summary>
    public Godot.Collections.Dictionary GetStatistics(int[] statistics = null) =>
        Call("get_statistics", statistics ?? Array.Empty<int>()).AsGodotDictionary();

    /// <summary>
    /// Endpoint transport statistics for one remote peer. Pass
    /// PlayFabParty.EndpointStatistic values to fetch a subset; null or empty
    /// returns all of them. The result data is the statistics dictionary.
    /// </summary>
    public PlayFabResult GetPeerStatistics(long peerId, int[] statistics = null) =>
        PlayFabResult.From(Call("get_peer_statistics", peerId, statistics ?? Array.Empty<int>()).AsGodotObject());

    public int GetDeviceConnectionType(int peerId) =>
        Call("get_device_connection_type", peerId).AsInt32();
}
