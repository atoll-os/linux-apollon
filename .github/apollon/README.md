# Linux for the Xiaomi Mi 10T Pro (`apollon`)

The kernel of [Atoll](https://github.com/atoll-os/atoll) on this phone. An early port, installed on one phone so far.
`atoll/device/xiaomi-apollon` in Atoll says what works and makes the zip from a release of this branch.

- Base: [sm8250-mainline](https://gitlab.postmarketos.org/soc/qualcomm-sm8250/linux) at tag
  `sm8250-7.2.0_git20261010` (3c5440e9dd3c), Linux 7.2.0, as one commit without its history.
- On top: the patches of [OmamobileApollo](https://github.com/Imdabossou/OmamobileApollo), each a commit with its author.
  The board, panel and modem work goes back to [Clap404](https://github.com/Clap404/pmos-xiaomi-apollo), the cameras to
  [royka1](https://github.com/royka1/apollo-linux).
- `sm8250-xiaomi-apollon.dts` switches off what was not tried on this phone: charging, the modem, the fingerprint reader.
  `sm8250-xiaomi-apollon-probe.dts` also switches off the storage, for tests with a system from memory.

**Charging:** the charger driver of the base counts the charge voltage in the steps of another chip and asks for 4.93 V
where this battery takes 4.48 V. The commit "set the charge voltage on the right scale" fixes that. Never run this phone
with charging on and without it.

`build.sh OUT DIST` builds a release. CI does the same (`.github/workflows/apollon-release.yml`).
