#ifndef slic3r_ElegooLink_hpp_
#define slic3r_ElegooLink_hpp_

#include "PrintHost.hpp"

namespace Slic3r {

class ElegooLink final : public PrintHost
{
public:
    explicit ElegooLink(const DynamicPrintConfig *config);
    const char *get_name() const override { return "Elegoo Link"; }
    std::string get_host() const override { return host; }
    bool can_test() const override { return true; }
    bool has_auto_discovery() const override { return false; }
    bool test(wxString &message) const override;
    wxString get_test_ok_msg() const override;
    wxString get_test_failed_msg(wxString &message) const override;
    PrintHostPostUploadActions get_post_upload_actions() const override { return PrintHostPostUploadAction::StartPrint; }
    bool upload(PrintHostUpload data, ProgressFn progress, ErrorFn error) const override;
    bool supports_canvas() const override { return true; }
    bool get_canvas_trays(std::vector<PrintHostCanvasTray> &trays, wxString &error) const override;

private:
    std::string host;
};

} // namespace Slic3r
#endif
