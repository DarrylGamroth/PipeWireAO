# Selected Port identity at Link creation

[SDK #18](https://github.com/DarrylGamroth/PipeWireAO/issues/18) asked whether
the factory must compare client-selected serials before registering a Link.
Keep the existing factory. Both reproduced client failures lost the original
selection before submission.

* The [RTC replacement test](https://github.com/DarrylGamroth/pipewireao-rtc/blob/6997ad8a6a957026ba2e46c107acd6824772c5ab/docs/validation/selected-links-20261228.md)
  replaced a private receiver between discovery and submission. The old
  client registered a transient Link. The updated client registered none.
* The [GUI worker test](https://github.com/DarrylGamroth/pipewireao-gui/blob/f9e76fb80d148e7a987f1cb57bb728f0da2261b4/docs/sample-link-validation.md)
  held a first Link pending while a different group drove collection.
  Checking the original Port and serial blocked both replacement cases
  before a proxy was created.

The five private-core probe cases in the issue gave the same results on
5.0.0+0 and the 5.0.1 candidate. Before the client processed replacement,
the held request registered zero Links. After processing, the same numeric
IDs registered one Paused Link to the successor. A missing Node with a
valid global Port and a valid Node with local index zero each registered
one Link, as did the current global IDs. All withdrew on disconnect.
The synthetic audio probe had no mixer and checked no active samples.

A registry round trip cannot make a prior selection atomic. Revisit an
opt-in serial check if a supported client still registers an unintended
Link despite preserving its selection, or if a consumer requires the core
to reject replacement during transit before any registration is visible.
