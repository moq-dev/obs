use proptest::prelude::*;
use proptest::test_runner::RngSeed;

pub(crate) fn cases() -> ProptestConfig {
	ProptestConfig {
		rng_seed: RngSeed::Fixed(0x6d6f715f696e6765),
		..Default::default()
	}
}

// URL-safe and unchanged by JSON/TOML escaping, so a substring check also
// detects disclosures after serialization and URL parsing.
pub(crate) fn secret() -> impl Strategy<Value = String> {
	any::<u128>().prop_map(|value| format!("secret-{value:032x}"))
}
