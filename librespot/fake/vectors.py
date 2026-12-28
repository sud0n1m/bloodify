import os,subprocess
W=os.environ.get("W") or os.path.join(os.path.dirname(os.path.abspath(__file__)),"../../out/fake")
v=subprocess.run([W+"/patched/fake/target/debug/fake","vectors"],capture_output=True,text=True).stdout.splitlines()
d={l.split(' ')[0]:l.split(' ')[1:] for l in v if not l.startswith(('id ','hashcash '))}
ids=[l.split(' ')[1:] for l in v if l.startswith('id ')]; hc=[l.split(' ')[1:] for l in v if l.startswith('hashcash ')]
o=['''/// Made by librespot's own Rust crates (`fake vectors`); see README.md.
namespace librespot

priv fn hex(s: str) -> Vec<u8> { std.enc.hex_decode_vec(s) ?? [] }
priv fn shown(b: [u8]) -> str { std.enc.hex_str(b) }

/// 1000 bytes of a known pattern.
priv fn pattern() -> Vec<u8> {
    let v: Vec<u8> = []
    for i in 0u32..1000 { v.push((i * i + 7 * i).to_u8()) }
    v
}

test "Shannon seals, opens and signs like the Rust crate" {
    let key: Vec<u8> = []
    for i in 0u32..32 { key.push((i * 37 + 11).to_u8()) }
    let s = Shannon.new(key)
    let r = Shannon.new(key)
    let cases: Vec<(u32, u64, str, str)> = [''']
for n,l in [(0,3),(1,1),(2,64),(3,257),(0xfffffffe,1000)]:
    a,b=d[f'shannon_{n}_{l}']; o.append(f'        ({n}, {l}, "{a}", "{b}"),')
o.append('''    ]
    for c in cases {
        let (n, len, sealed, mac) = c
        let b = pattern()
        b.truncate(len)
        s.nonce(n)
        // The header alone, then the rest.
        let cut = if len < 3 { len } else { 3 }
        let v = b.view_of_mut()
        s.seal(mut v[0..cut])
        s.seal(mut v[cut..len])
        let m: [u8; 4] = [0; 4]
        s.finish(mut m)
        assert shown(b) == sealed
        assert shown(m) == mac
        r.nonce(n)
        let w = b.view_of_mut()
        r.unseal(mut w[0..cut])
        r.unseal(mut w[cut..len])
        r.finish(mut m)
        assert shown(m) == mac
        assert b.view_of() == pattern().view_of()[0..len]
    }
}

test "Shannon agrees over keys of 1 to 39 bytes and 1950 packets" {
    let p = pattern()
    let all = std.crypto.Sha1.new()
    for klen in 1u64..40 {
        let s = Shannon.new(p.view_of()[0..klen])
        for n in 0u32..50 {
            s.nonce(n * 77777)
            let b = p.slice(n.to_u64(), (n.to_u64() * 13) % 900 + 50)
            s.seal(mut b)
            let mac: [u8; 16] = [0; 16]
            s.finish(mut mac)
            all.update(b)
            all.update(mac)
        }
    }
    assert shown(all.finish()) == "'''+d['shannon_many'][0]+'''"
}

test "AES-128-CTR agrees, from any byte on" {
    let key: [u8; 16] = b"\\x01\\x23\\x45\\x67\\x89\\xab\\xcd\\xef\\xfe\\xdc\\xba\\x98\\x76\\x54\\x32\\x10"
    let c = AudioCipher.new(key)
    let p = pattern()
    c.apply(0, mut p)
    assert shown(p.view_of()[0..64]) == "'''+d['ctr'][0]+'''"
    assert shown(std.crypto.sha1(p)) == "'''+d['ctr_sha'][0]+'''"
    // Cut anywhere, it is the same stream.
    let q = pattern()
    let v = q.view_of_mut()
    c.apply(0, mut v[0..7])
    c.apply(7, mut v[7..500])
    c.apply(500, mut v[500..1000])
    assert p == q
    let cases: Vec<(u64, str)> = [''')
for a in (167,65536,9999999,(1<<33)+5): o.append(f'        ({a}, "{d[f"ctr_at_{a}"][0]}"),')
o.append('''    ]
    for x in cases {
        let (at, want) = x
        let b: Vec<u8> = Vec.filled(40, 0)
        c.apply(at, mut b)
        assert shown(b) == want
    }
}

test "ids agree" {''')
for a,b in ids:
    if b!='bad': o.append(f'''    assert (Id.parse("{a}") is .Some(x) && shown(x.bytes()) == "{b}" && x.text() == "{a}")''')
o.append('''    // One more than 16 bytes hold.
    assert Id.parse("7N42dgm5tFLK9N8MT7fHC8") is .None
    assert Id.parse("7N42dgm5tFLK9N8MT7fHC") is .None
    assert Id.parse("7N42dgm5tFLK9N8MT7fH-7") is .None
}

test "the hash puzzle's answers agree" {''')
for a,b,l,s in hc: o.append(f'    assert solve_hashcash(hex("{a}"), hex("{b}"), {l}, 10_000_000) is .Some(s) && shown(s) == "{s}"')
o.append('''}

test "the keys after the exchange agree" {
    let p = pattern()
    let k = LineKeys.derive(p.view_of()[5..100], p.view_of()[0..700])''')
a,b,c=d['keys']
o.append(f'''    assert shown(k.answer) == "{a}"
    assert shown(k.send) == "{b}"
    assert shown(k.receive) == "{c}"
}}

test "Diffie-Hellman agrees" {{
    let p = pattern()
    // librespot reads its secret with the lowest byte first.
    let secret = p.slice(1, 96)
    secret.reverse()
    assert shown(dh_public(secret)) == "{d['dh_public'][0]}"
    assert shown(dh_shared(secret, p.view_of()[200..296])) == "{d['dh_shared'][0]}"
}}

test "an RSA signature of the rsa crate is taken, a changed one is not" {{
    let n = "{d['rsa_n'][0]}"
    let sig = hex("{d['rsa_sig'][0]}")
    let p = pattern()
    assert rsa_verifies(n, p.view_of()[0..96], sig)
    assert !rsa_verifies(n, p.view_of()[0..97], sig)
    assert !rsa_verifies(SPOTIFY_KEY, p.view_of()[0..96], sig)
    sig[100] = sig[100] ^ 1
    assert !rsa_verifies(n, p.view_of()[0..96], sig)
}}''')
o.append(f"""
test "the messages of a sign-in are the Rust crate's, byte for byte" {{
    let p = pattern()
    let secret = std.Redacted.new(p.slice(0, 50))
    assert shown(hello_message(p.view_of()[0..96], p.view_of()[0..16], false)) == "{d['msg_hello'][0]}"
    assert shown(answer_message(p.view_of()[0..20])) == "{d['msg_answer'][0]}"
    let token = Credential {{ form: 3, secret: secret.clone() }}
    let kept = Credential {{ user: "someone", form: 1, secret }}
    assert shown(login_message(token, "device", false)) == "{d['msg_login_token'][0]}"
    assert shown(login_message(kept, "device", false)) == "{d['msg_login_kept'][0]}"
    assert shown(client_token_request("device", "15.2", false)) == "{d['msg_client_token'][0]}"
    assert shown(login5_request(kept, "device", [], [])) == "{d['msg_login5'][0]}"
}}""")
o.append(f"""
test "the messages of changes are the Rust crate's, byte for byte" {{
    let rows = [Row {{ uri: "spotify:track:a", mark: "0102" }}, Row {{ uri: "spotify:track:b", mark: "0304" }}, Row {{ uri: "spotify:track:x" }}, Row {{ uri: "spotify:track:y" }}, Row {{ uri: "spotify:track:a", mark: "0506" }}]
    let list: Vec<Row> = [r.clone() for r in rows]
    assert fn_changes(list, .Remove {{ picks: [pick_at(list, 0), pick_at(list, 4)] }}) == "{d['chg_remove'][0]}"
    let fresh: Vec<Row> = [Row {{ uri: "spotify:track:b", added_by: "someone", added_ms: 1_700_000_000_001 }}, Row {{ uri: "spotify:track:c" }}]
    assert fn_changes(list, .Add {{ rows: fresh, place: place_at(list, 2, []) }}) == "{d['chg_add'][0]}"
    assert fn_changes(list, .Add {{ rows: [Row {{ uri: "spotify:track:b" }}], place: place_at(list, 0, []) }}) == "{d['chg_add_first'][0]}"
    assert fn_changes(list, .Add {{ rows: [Row {{ uri: "spotify:track:b" }}], place: place_at(list, 5, []) }}) == "{d['chg_add_last'][0]}"
    let short: Vec<Row> = [rows[3].clone(), rows[1].clone(), rows[0].clone()]
    assert fn_changes(short, .Move {{ picks: [pick_at(short, 2)], place: place_at(short, 1, [2]) }}) == "{d['chg_move'][0]}"
    assert fn_changes(list, .Words {{ name: .Some("New"), about: .Some("") }}) == "{d['chg_words'][0]}"
    assert fn_changes(list, .Show {{ pick: pick_at(list, 1), on: true }}) == "{d['chg_show'][0]}"
    assert shown(saved_message("someone", "collection", [Row {{ uri: "spotify:track:a" }}], true, 1_700_000_000)) == "{d['chg_like'][0]}"
    assert shown(saved_message("someone", "collection", [Row {{ uri: "spotify:track:b" }}], false, 1_700_000_000)) == "{d['chg_unlike'][0]}"
}}

priv fn fn_changes(list: Vec<Row>, plan: Plan) -> str {{
    let .Some(s) = shape(list, plan) else {{ return "unclear" }}
    let revision: Vec<u8> = if s.based {{ std.bytes.of_str("revision") }} else {{ [] }}
    shown(changes_message(revision, s.ops, "someone", 1_700_000_000_000))
}}""")
open(__import__('os').path.join(__import__('os').path.dirname(__import__('os').path.abspath(__file__)),'..','vectors_tests.blood'),'w').write('\n'.join(o)+'\n')
